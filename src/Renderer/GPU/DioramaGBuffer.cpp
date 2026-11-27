// SPDX-License-Identifier: AGPL-3.0-or-later

#include "DioramaGBuffer.h"

#include <cstring>

#ifndef XUO_HEADLESS_UNIT_TEST
#include <common/logging/logging.h>
#endif

namespace {

static const DioramaGBufferTargetSpec kTargetSpecs[kDioramaGBufferTargetCount] = {
    {
        DioramaGBufferTarget::Albedo,
        "Albedo",
        SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER,
        4u,
        false,
        true,
        false,
    },
    {
        DioramaGBufferTarget::WorldNormal,
        "WorldNormal",
        SDL_GPU_TEXTUREFORMAT_R10G10B10A2_UNORM,
        SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER,
        4u,
        false,
        true,
        false,
    },
    {
        DioramaGBufferTarget::Orm,
        "ORM",
        SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER,
        4u,
        false,
        true,
        false,
    },
    {
        DioramaGBufferTarget::Emissive,
        "Emissive",
        SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
        SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER,
        8u,
        false,
        true,
        false,
    },
    {
        DioramaGBufferTarget::Depth,
        "Depth",
        SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
        SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER,
        4u,
        true,
        false,
        false,
    },
    {
        DioramaGBufferTarget::MotionVectors,
        "MotionVectors",
        SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT,
        SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER |
            SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE,
        4u,
        false,
        false,
        true,
    },
    {
        DioramaGBufferTarget::ReactiveMask,
        "ReactiveMask",
        SDL_GPU_TEXTUREFORMAT_R8_UNORM,
        SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER |
            SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE,
        1u,
        false,
        false,
        true,
    },
};

static inline SDL_FColor DefaultClearColorForTarget(DioramaGBufferTarget target)
{
    switch (target)
    {
        case DioramaGBufferTarget::WorldNormal:
            // Encoded +Z up normal (0.5, 0.5, 1.0, 0.0) in RGB10A2_UNORM
            return SDL_FColor{ 0.5f, 0.5f, 1.0f, 0.0f };
        case DioramaGBufferTarget::Orm:
            // Default PBR material: AO=1.0, Roughness=0.85, Metallic=0.0, Wetness=0.0
            return SDL_FColor{ 1.0f, 0.85f, 0.0f, 0.0f };
        case DioramaGBufferTarget::Albedo:
        case DioramaGBufferTarget::Emissive:
        case DioramaGBufferTarget::MotionVectors:
        case DioramaGBufferTarget::ReactiveMask:
        case DioramaGBufferTarget::Depth:
        case DioramaGBufferTarget::Count:
        default:
            return SDL_FColor{ 0.0f, 0.0f, 0.0f, 0.0f };
    }
}

} // namespace

const DioramaGBufferTargetSpec &DioramaGBuffer_GetTargetSpec(DioramaGBufferTarget target)
{
    const uint32_t idx = static_cast<uint32_t>(target);
    if (idx >= kDioramaGBufferTargetCount)
    {
        return kTargetSpecs[0];
    }
    return kTargetSpecs[idx];
}

uint32_t DioramaGBuffer_GetTotalBytesPerPixel()
{
    uint32_t total = 0u;
    for (uint32_t i = 0u; i < kDioramaGBufferTargetCount; ++i)
    {
        total += kTargetSpecs[i].bytesPerPixel;
    }
    return total;
}

uint64_t DioramaGBuffer_ComputeFootprintBytes(uint32_t width, uint32_t height)
{
    if (width == 0u || height == 0u)
    {
        return 0ull;
    }
    return uint64_t(width) * uint64_t(height) * uint64_t(DioramaGBuffer_GetTotalBytesPerPixel());
}

uint32_t DioramaGBuffer_GetGeometryMrtCount()
{
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < kDioramaGBufferTargetCount; ++i)
    {
        if (kTargetSpecs[i].isGeometryMrt)
        {
            ++count;
        }
    }
    return count;
}

uint32_t DioramaGBuffer_GetColorTargetCount()
{
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < kDioramaGBufferTargetCount; ++i)
    {
        if (!kTargetSpecs[i].isDepth)
        {
            ++count;
        }
    }
    return count;
}

float DioramaGBuffer_EncodeReactiveMask(uint8_t flags)
{
    return float(flags) / 255.0f;
}

uint8_t DioramaGBuffer_DecodeReactiveMask(float unormValue)
{
    if (unormValue <= 0.0f)
    {
        return 0u;
    }
    if (unormValue >= 1.0f)
    {
        return 255u;
    }
    return static_cast<uint8_t>(unormValue * 255.0f + 0.5f);
}

DioramaGBuffer::DioramaGBuffer()
    : m_width(0u)
    , m_height(0u)
    , m_allocatedBytes(0ull)
    , m_resizeGeneration(0u)
    , m_allocated(false)
{
    memset(m_textures, 0, sizeof(m_textures));
}

DioramaGBuffer::~DioramaGBuffer()
{
    // Callers must call Release(device) while the SDL_GPUDevice is still alive.
    memset(m_textures, 0, sizeof(m_textures));
    m_width = 0u;
    m_height = 0u;
    m_allocatedBytes = 0ull;
    m_allocated = false;
}

bool DioramaGBuffer::EnsureAllocated(
    SDL_GPUDevice *device, uint32_t width, uint32_t height, int rendererTier)
{
    // Strict lazy-allocation invariant: 0 bytes allocated unless RendererTier == 2.
    if (rendererTier != kDioramaRendererTierB_Diorama || width == 0u || height == 0u)
    {
        Release(device);
        return false;
    }

    if (device == nullptr)
    {
        return false;
    }

    if (m_allocated && m_width == width && m_height == height)
    {
        return true;
    }

    Release(device);

#ifndef XUO_HEADLESS_UNIT_TEST
    for (uint32_t i = 0u; i < kDioramaGBufferTargetCount; ++i)
    {
        const DioramaGBufferTargetSpec &spec = kTargetSpecs[i];
        SDL_GPUTextureCreateInfo info = {};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = spec.format;
        info.usage = spec.usage;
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
                "DioramaGBuffer: SDL_CreateGPUTexture(%s %ux%u fmt=%d usage=0x%x) failed: %s",
                spec.name,
                width,
                height,
                int(spec.format),
                unsigned(spec.usage),
                SDL_GetError());
            Release(device);
            return false;
        }
        m_textures[i] = tex;
    }
#else
    for (uint32_t i = 0u; i < kDioramaGBufferTargetCount; ++i)
    {
        // Distinct non-null sentinel pointers for headless L1 ownership verification.
        m_textures[i] = reinterpret_cast<SDL_GPUTexture *>(uintptr_t(i + 1u));
    }
#endif

    m_width = width;
    m_height = height;
    m_allocatedBytes = DioramaGBuffer_ComputeFootprintBytes(width, height);
    ++m_resizeGeneration;
    m_allocated = true;

#ifndef XUO_HEADLESS_UNIT_TEST
    Info(
        Renderer,
        "MOD-039 DioramaGBuffer allocated: %ux%u targets=%u bpp=%u bytes=%llu (%.2f MB; "
        "1440pLayout=%.2f MB)",
        m_width,
        m_height,
        kDioramaGBufferTargetCount,
        DioramaGBuffer_GetTotalBytesPerPixel(),
        static_cast<unsigned long long>(m_allocatedBytes),
        double(m_allocatedBytes) / (1000.0 * 1000.0),
        double(kDioramaGBuffer1440pBytes) / (1000.0 * 1000.0));
#endif

    return true;
}

void DioramaGBuffer::Release(SDL_GPUDevice *device)
{
#ifndef XUO_HEADLESS_UNIT_TEST
    if (device != nullptr)
    {
        for (uint32_t i = 0u; i < kDioramaGBufferTargetCount; ++i)
        {
            if (m_textures[i] != nullptr)
            {
                SDL_ReleaseGPUTexture(device, m_textures[i]);
                m_textures[i] = nullptr;
            }
        }
    }
#else
    (void)device;
    memset(m_textures, 0, sizeof(m_textures));
#endif

    m_width = 0u;
    m_height = 0u;
    m_allocatedBytes = 0ull;
    m_allocated = false;
}

SDL_GPUTexture *DioramaGBuffer::GetTexture(DioramaGBufferTarget target) const
{
    const uint32_t idx = static_cast<uint32_t>(target);
    if (!m_allocated || idx >= kDioramaGBufferTargetCount)
    {
        return nullptr;
    }
    return m_textures[idx];
}

uint32_t DioramaGBuffer::FillGeometryColorTargets(
    SDL_GPUColorTargetInfo outTargets[kDioramaGBufferGeometryMrtCount], bool clear) const
{
    if (!m_allocated || outTargets == nullptr)
    {
        return 0u;
    }
    uint32_t outIdx = 0u;
    for (uint32_t i = 0u; i < kDioramaGBufferTargetCount; ++i)
    {
        if (!kTargetSpecs[i].isGeometryMrt)
        {
            continue;
        }
        SDL_GPUColorTargetInfo &info = outTargets[outIdx++];
        memset(&info, 0, sizeof(info));
        info.texture = m_textures[i];
        info.load_op = clear ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        info.store_op = SDL_GPU_STOREOP_STORE;
        info.clear_color = DefaultClearColorForTarget(kTargetSpecs[i].target);
        info.cycle = false;
    }
    return outIdx;
}

uint32_t DioramaGBuffer::FillAllColorTargets(
    SDL_GPUColorTargetInfo outTargets[kDioramaGBufferColorTargetCount], bool clear) const
{
    if (!m_allocated || outTargets == nullptr)
    {
        return 0u;
    }
    uint32_t outIdx = 0u;
    for (uint32_t i = 0u; i < kDioramaGBufferTargetCount; ++i)
    {
        if (kTargetSpecs[i].isDepth)
        {
            continue;
        }
        SDL_GPUColorTargetInfo &info = outTargets[outIdx++];
        memset(&info, 0, sizeof(info));
        info.texture = m_textures[i];
        info.load_op = clear ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        info.store_op = SDL_GPU_STOREOP_STORE;
        info.clear_color = DefaultClearColorForTarget(kTargetSpecs[i].target);
        info.cycle = false;
    }
    return outIdx;
}

SDL_GPUDepthStencilTargetInfo DioramaGBuffer::MakeDepthTarget(bool clear) const
{
    SDL_GPUDepthStencilTargetInfo ds = {};
    ds.texture = GetDepth();
    ds.clear_depth = 1.0f;
    ds.clear_stencil = 0u;
    ds.load_op = clear ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
    ds.store_op = SDL_GPU_STOREOP_STORE;
    ds.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
    ds.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
    ds.cycle = false;
    return ds;
}

bool DioramaGBuffer::ClearAll(SDL_GPUCommandBuffer *cmdBuf) const
{
    if (!m_allocated || cmdBuf == nullptr)
    {
        return false;
    }
#ifndef XUO_HEADLESS_UNIT_TEST
    SDL_GPUColorTargetInfo colorTargets[kDioramaGBufferColorTargetCount] = {};
    const uint32_t colorCount = FillAllColorTargets(colorTargets, true);
    if (colorCount == 0u)
    {
        return false;
    }
    SDL_GPUDepthStencilTargetInfo depthTarget = MakeDepthTarget(true);
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmdBuf, colorTargets, colorCount, &depthTarget);
    if (pass == nullptr)
    {
        return false;
    }
    SDL_EndGPURenderPass(pass);
    return true;
#else
    return true;
#endif
}
