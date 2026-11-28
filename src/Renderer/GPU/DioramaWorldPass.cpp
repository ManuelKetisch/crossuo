// SPDX-License-Identifier: AGPL-3.0-or-later

#include "DioramaWorldPass.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <glm/gtc/type_ptr.hpp>
#include <utility>

#ifndef XUO_HEADLESS_UNIT_TEST
#include <common/logging/logging.h>
#if defined(XUO_DIORAMA_HAS_WORLD_METALLIB)
#include "diorama_world_metal.h"
#endif
#endif

namespace {

struct DioramaChunkGpuBuffers
{
    SDL_GPUBuffer *vb = nullptr;
    SDL_GPUBuffer *ib = nullptr;
    uint32_t vbBytes = 0u;
    uint32_t ibBytes = 0u;
    uint32_t vbCapacity = 0u;
    uint32_t ibCapacity = 0u;
    uint32_t vertexCount = 0u;
    uint32_t opaqueIndexCount = 0u;
    uint32_t shadowProxyIndexOffset = 0u;
    uint32_t shadowProxyIndexCount = 0u;
};

// Byte-exact match to DioramaWorldVertexUniforms in shaders/diorama_world.metal
struct DioramaWorldVertexGpuUniforms
{
    float viewProj[16];
    float depthAndTime[4];    // x = worldDepthRef, y = timeSeconds, z = nearZ, w = farZ
    float cutawayAndFlags[4]; // x = maxDrawZ, y = noDrawRoof, z = 0, w = 0
};

// Byte-exact match to DioramaWorldFragmentUniforms in shaders/diorama_world.metal
struct DioramaWorldFragmentGpuUniforms
{
    float timeAndTuning[4]; // x = timeSeconds, y = emissiveScale, z = detailStrength, w = 0
};

static inline uint32_t Align16U32(uint32_t v)
{
    return (v + 15u) & ~15u;
}

} // namespace

DioramaWorldPass::DioramaWorldPass()
    : m_boundDevice(nullptr)
    , m_vs(nullptr)
    , m_fs(nullptr)
    , m_pipeline(nullptr)
    , m_transferBuffer(nullptr)
    , m_transferCapacity(0u)
    , m_initialized(false)
    , m_cache(kDioramaChunkCacheMaxBudgetBytes)
    , m_frameIndex(0ull)
    , m_lastMapIndex(-1)
    , m_lastMaxDrawZ(127)
    , m_lastNoDrawRoof(false)
    , m_activeDrawListDirty(true)
    , m_lastFrameDrawCalls(0u)
    , m_lastFrameTriangles(0u)
{
    m_cache.SetEvictCallback(&DioramaWorldPass::OnChunkEvicted, this);
}

DioramaWorldPass::~DioramaWorldPass()
{
    // Callers should invoke Shutdown(device) while SDL_GPUDevice is alive.
    m_cache.SetEvictCallback(nullptr, nullptr);
    m_cache.ReleaseAll();
    m_vs = nullptr;
    m_fs = nullptr;
    m_pipeline = nullptr;
    m_transferBuffer = nullptr;
    m_transferCapacity = 0u;
    m_boundDevice = nullptr;
    m_initialized = false;
}

void DioramaWorldPass::OnChunkEvicted(DioramaCachedChunk &chunk, void *userData)
{
    DioramaWorldPass *self = static_cast<DioramaWorldPass *>(userData);
    if (self != nullptr)
    {
        self->ReleaseChunkGpuBuffers(chunk);
    }
}

void DioramaWorldPass::ReleaseChunkGpuBuffers(DioramaCachedChunk &chunk)
{
    // Clear active draw refs whenever any underlying GPU buffer is released so
    // GetActiveDrawChunks() can never expose a dangling SDL_GPUBuffer* handle.
    m_activeDrawChunks.clear();
    m_activeDrawListDirty = true;

    DioramaChunkGpuBuffers *gpu = static_cast<DioramaChunkGpuBuffers *>(chunk.gpuUserHandle);
    if (gpu == nullptr)
    {
        return;
    }
#ifndef XUO_HEADLESS_UNIT_TEST
    if (m_boundDevice != nullptr)
    {
        if (gpu->vb != nullptr)
        {
            SDL_ReleaseGPUBuffer(m_boundDevice, gpu->vb);
        }
        if (gpu->ib != nullptr)
        {
            SDL_ReleaseGPUBuffer(m_boundDevice, gpu->ib);
        }
    }
#endif
    delete gpu;
    chunk.gpuUserHandle = nullptr;
    chunk.gpuUploaded = false;
}

bool DioramaWorldPass::Init(SDL_GPUDevice *device)
{
    if (m_initialized && m_boundDevice == device)
    {
        return true;
    }
    if (device == nullptr)
    {
        return false;
    }

    m_boundDevice = device;

#ifndef XUO_HEADLESS_UNIT_TEST
#if defined(XUO_DIORAMA_HAS_WORLD_METALLIB)
    const SDL_GPUShaderFormat supported = SDL_GetGPUShaderFormats(device);
    if ((supported & SDL_GPU_SHADERFORMAT_METALLIB) == 0u)
    {
        Warning(
            Renderer,
            "DioramaWorldPass: SDL_GPU device does not advertise METALLIB format (formats=0x%x)",
            supported);
        return false;
    }

    SDL_GPUShaderCreateInfo vsInfo = {};
    vsInfo.code = kDioramaWorldMetallib;
    vsInfo.code_size = kDioramaWorldMetallib_size;
    vsInfo.entrypoint = "vs_diorama_world";
    vsInfo.format = SDL_GPU_SHADERFORMAT_METALLIB;
    vsInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
    vsInfo.num_samplers = 0u;
    vsInfo.num_storage_textures = 0u;
    vsInfo.num_storage_buffers = 0u;
    vsInfo.num_uniform_buffers = 1u;

    m_vs = SDL_CreateGPUShader(device, &vsInfo);
    if (m_vs == nullptr)
    {
        Error(
            Renderer,
            "DioramaWorldPass: SDL_CreateGPUShader(vs_diorama_world) failed: %s",
            SDL_GetError());
        Shutdown(device);
        return false;
    }

    SDL_GPUShaderCreateInfo fsInfo = {};
    fsInfo.code = kDioramaWorldMetallib;
    fsInfo.code_size = kDioramaWorldMetallib_size;
    fsInfo.entrypoint = "fs_diorama_world";
    fsInfo.format = SDL_GPU_SHADERFORMAT_METALLIB;
    fsInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    fsInfo.num_samplers = 0u;
    fsInfo.num_storage_textures = 0u;
    fsInfo.num_storage_buffers = 0u;
    fsInfo.num_uniform_buffers = 1u;

    m_fs = SDL_CreateGPUShader(device, &fsInfo);
    if (m_fs == nullptr)
    {
        Error(
            Renderer,
            "DioramaWorldPass: SDL_CreateGPUShader(fs_diorama_world) failed: %s",
            SDL_GetError());
        Shutdown(device);
        return false;
    }

    SDL_GPUVertexBufferDescription vbDesc = {};
    vbDesc.slot = 0u;
    vbDesc.pitch = uint32_t(sizeof(DioramaWorldVertex));
    vbDesc.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
    vbDesc.instance_step_rate = 0u;

    SDL_GPUVertexAttribute attrs[8] = {};
    attrs[0].location = 0u;
    attrs[0].buffer_slot = 0u;
    attrs[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3;
    attrs[0].offset = uint32_t(offsetof(DioramaWorldVertex, pos));

    attrs[1].location = 1u;
    attrs[1].buffer_slot = 0u;
    attrs[1].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3;
    attrs[1].offset = uint32_t(offsetof(DioramaWorldVertex, normal));

    attrs[2].location = 2u;
    attrs[2].buffer_slot = 0u;
    attrs[2].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
    attrs[2].offset = uint32_t(offsetof(DioramaWorldVertex, uv));

    attrs[3].location = 3u;
    attrs[3].buffer_slot = 0u;
    attrs[3].format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM;
    attrs[3].offset = uint32_t(offsetof(DioramaWorldVertex, albedoRgba));

    attrs[4].location = 4u;
    attrs[4].buffer_slot = 0u;
    attrs[4].format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM;
    attrs[4].offset = uint32_t(offsetof(DioramaWorldVertex, ormRgba));

    attrs[5].location = 5u;
    attrs[5].buffer_slot = 0u;
    attrs[5].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
    attrs[5].offset = uint32_t(offsetof(DioramaWorldVertex, emissive));

    attrs[6].location = 6u;
    attrs[6].buffer_slot = 0u;
    attrs[6].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT;
    attrs[6].offset = uint32_t(offsetof(DioramaWorldVertex, worldZ));

    attrs[7].location = 7u;
    attrs[7].buffer_slot = 0u;
    attrs[7].format = SDL_GPU_VERTEXELEMENTFORMAT_UINT;
    attrs[7].offset = uint32_t(offsetof(DioramaWorldVertex, materialFlags));

    SDL_GPUColorTargetDescription colorDescs[kDioramaGBufferGeometryMrtCount] = {};
    colorDescs[0].format = DioramaGBuffer_GetTargetSpec(DioramaGBufferTarget::Albedo).format;
    colorDescs[1].format = DioramaGBuffer_GetTargetSpec(DioramaGBufferTarget::WorldNormal).format;
    colorDescs[2].format = DioramaGBuffer_GetTargetSpec(DioramaGBufferTarget::Orm).format;
    colorDescs[3].format = DioramaGBuffer_GetTargetSpec(DioramaGBufferTarget::Emissive).format;

    SDL_GPUGraphicsPipelineCreateInfo pipInfo = {};
    pipInfo.vertex_shader = m_vs;
    pipInfo.fragment_shader = m_fs;
    pipInfo.vertex_input_state.vertex_buffer_descriptions = &vbDesc;
    pipInfo.vertex_input_state.num_vertex_buffers = 1u;
    pipInfo.vertex_input_state.vertex_attributes = attrs;
    pipInfo.vertex_input_state.num_vertex_attributes = 8u;
    pipInfo.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;

    pipInfo.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    pipInfo.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    pipInfo.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    pipInfo.rasterizer_state.enable_depth_clip = true;

    pipInfo.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;

    pipInfo.depth_stencil_state.enable_depth_test = true;
    pipInfo.depth_stencil_state.enable_depth_write = true;
    pipInfo.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
    pipInfo.depth_stencil_state.enable_stencil_test = false;

    pipInfo.target_info.color_target_descriptions = colorDescs;
    pipInfo.target_info.num_color_targets = kDioramaGBufferGeometryMrtCount;
    pipInfo.target_info.has_depth_stencil_target = true;
    pipInfo.target_info.depth_stencil_format =
        DioramaGBuffer_GetTargetSpec(DioramaGBufferTarget::Depth).format;

    m_pipeline = SDL_CreateGPUGraphicsPipeline(device, &pipInfo);
    if (m_pipeline == nullptr)
    {
        Error(
            Renderer,
            "DioramaWorldPass: SDL_CreateGPUGraphicsPipeline(4-MRT) failed: %s",
            SDL_GetError());
        Shutdown(device);
        return false;
    }

    m_initialized = true;
    Info(
        Renderer,
        "MOD-040 DioramaWorldPass initialized (offline metallib: %zu B, 4-MRT + D32F, "
        "chunkBudget=%.2f MB)",
        kDioramaWorldMetallib_size,
        double(m_cache.GetMaxBudgetBytes()) / (1024.0 * 1024.0));
    return true;
#else
    (void)device;
    return false;
#endif
#else
    m_initialized = true;
    return true;
#endif
}

void DioramaWorldPass::ReleaseAllResources(SDL_GPUDevice *device)
{
    if (device != nullptr)
    {
        m_boundDevice = device;
    }
    m_cache.ReleaseAll();
    m_visibleKeys.clear();
    m_prevVisibleKeys.clear();
    m_pendingUploadKeys.clear();
    m_pendingUploadSet.clear();
    m_activeDrawChunks.clear();
    m_activeDrawListDirty = true;
    m_lastMapIndex = -1;
    m_lastMaxDrawZ = 127;
    m_lastNoDrawRoof = false;
    m_lastFrameDrawCalls = 0u;
    m_lastFrameTriangles = 0u;

#ifndef XUO_HEADLESS_UNIT_TEST
    if (m_boundDevice != nullptr && m_transferBuffer != nullptr)
    {
        SDL_ReleaseGPUTransferBuffer(m_boundDevice, m_transferBuffer);
    }
#endif
    m_transferBuffer = nullptr;
    m_transferCapacity = 0u;
}

void DioramaWorldPass::Shutdown(SDL_GPUDevice *device)
{
    ReleaseAllResources(device);
#ifndef XUO_HEADLESS_UNIT_TEST
    SDL_GPUDevice *dev = (device != nullptr) ? device : m_boundDevice;
    if (dev != nullptr)
    {
        if (m_pipeline != nullptr)
        {
            SDL_ReleaseGPUGraphicsPipeline(dev, m_pipeline);
        }
        if (m_vs != nullptr)
        {
            SDL_ReleaseGPUShader(dev, m_vs);
        }
        if (m_fs != nullptr)
        {
            SDL_ReleaseGPUShader(dev, m_fs);
        }
    }
#endif
    m_pipeline = nullptr;
    m_vs = nullptr;
    m_fs = nullptr;
    m_boundDevice = nullptr;
    m_initialized = false;
}

void DioramaWorldPass::BeginVisibleChunkSet(uint8_t mapIndex, int32_t maxDrawZ, bool noDrawRoof)
{
    ++m_frameIndex;
    if (m_lastMapIndex >= 0 && m_lastMapIndex != int32_t(mapIndex))
    {
        m_cache.InvalidateMap(static_cast<uint8_t>(m_lastMapIndex));
        m_pendingUploadKeys.clear();
        m_pendingUploadSet.clear();
        m_activeDrawChunks.clear();
        m_activeDrawListDirty = true;
    }
    if (maxDrawZ != m_lastMaxDrawZ || noDrawRoof != m_lastNoDrawRoof)
    {
        m_cache.MarkDirtyForCutaway(maxDrawZ, noDrawRoof);
        m_activeDrawListDirty = true;
    }
    m_lastMapIndex = int32_t(mapIndex);
    m_lastMaxDrawZ = maxDrawZ;
    m_lastNoDrawRoof = noDrawRoof;
    m_prevVisibleKeys.swap(m_visibleKeys);
    m_visibleKeys.clear();
}

bool DioramaWorldPass::NeedsChunkBuild(const DioramaChunkKey &key, uint32_t contentSignature)
{
    DioramaCachedChunk *entry = m_cache.FindAndTouch(key, m_frameIndex);
    if (entry == nullptr)
    {
        return true;
    }
    if (entry->dirty || entry->builtMaxDrawZ != m_lastMaxDrawZ ||
        entry->builtNoDrawRoof != m_lastNoDrawRoof ||
        entry->builtContentSignature != contentSignature)
    {
        return true;
    }

    m_visibleKeys.push_back(key);
    if (!entry->gpuUploaded && !entry->mesh.vertices.empty() && !entry->mesh.indices.empty())
    {
        if (m_pendingUploadSet.insert(key).second)
        {
            m_pendingUploadKeys.push_back(key);
        }
    }
    return false;
}

void DioramaWorldPass::SubmitChunk(const DioramaChunkInput &input)
{
    DioramaChunkMeshData mesh;
    DioramaWorldMesh_BuildChunk(input, &mesh);

    DioramaCachedChunk *entry = m_cache.InsertOrUpdate(input, std::move(mesh), m_frameIndex, 0ull);
    if (entry != nullptr)
    {
        m_visibleKeys.push_back(input.key);
        if (!entry->mesh.vertices.empty() && !entry->mesh.indices.empty())
        {
            if (m_pendingUploadSet.insert(input.key).second)
            {
                m_pendingUploadKeys.push_back(input.key);
            }
        }
    }
}

void DioramaWorldPass::EndVisibleChunkSet()
{
    if (!m_activeDrawListDirty && m_visibleKeys != m_prevVisibleKeys)
    {
        m_activeDrawListDirty = true;
    }
}

void DioramaWorldPass::InvalidateMap(uint8_t mapIndex)
{
    m_cache.InvalidateMap(mapIndex);
    m_pendingUploadKeys.clear();
    m_pendingUploadSet.clear();
    m_activeDrawChunks.clear();
    m_activeDrawListDirty = true;
}

void DioramaWorldPass::InvalidateAllChunks()
{
    m_cache.InvalidateAll();
}

bool DioramaWorldPass::EnsureTransferCapacity(SDL_GPUDevice *device, uint32_t requiredBytes)
{
    if (device == nullptr || requiredBytes == 0u)
    {
        return false;
    }
    if (m_transferBuffer != nullptr && m_transferCapacity >= requiredBytes)
    {
        return true;
    }
#ifndef XUO_HEADLESS_UNIT_TEST
    uint32_t newCap = (m_transferCapacity > 0u) ? m_transferCapacity : (512u * 1024u);
    while (newCap < requiredBytes)
    {
        if (newCap > (UINT32_MAX / 2u))
        {
            newCap = requiredBytes;
            break;
        }
        newCap *= 2u;
    }
    SDL_GPUTransferBufferCreateInfo xferInfo = {};
    xferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    xferInfo.size = newCap;
    SDL_GPUTransferBuffer *newBuf = SDL_CreateGPUTransferBuffer(device, &xferInfo);
    if (newBuf == nullptr)
    {
        Error(
            Renderer,
            "DioramaWorldPass: SDL_CreateGPUTransferBuffer(%u) failed: %s",
            newCap,
            SDL_GetError());
        return false;
    }
    if (m_transferBuffer != nullptr)
    {
        SDL_ReleaseGPUTransferBuffer(device, m_transferBuffer);
    }
    m_transferBuffer = newBuf;
    m_transferCapacity = newCap;
#else
    m_transferCapacity = requiredBytes;
#endif
    return true;
}

uint32_t DioramaWorldPass::UploadDirtyChunks(SDL_GPUDevice *device, SDL_GPUCopyPass *copyPass)
{
    if (device == nullptr || copyPass == nullptr || m_pendingUploadKeys.empty())
    {
        return 0u;
    }
    m_boundDevice = device;

    struct PendingUploadItem
    {
        DioramaChunkKey key;
        uint32_t vbOffset;
        uint32_t vbBytes;
        uint32_t ibOffset;
        uint32_t ibBytes;
    };

    std::vector<PendingUploadItem> items;
    items.reserve(m_pendingUploadKeys.size());

    uint32_t totalStagingBytes = 0u;
    for (size_t i = 0u; i < m_pendingUploadKeys.size(); ++i)
    {
        const DioramaCachedChunk *entry = m_cache.FindConst(m_pendingUploadKeys[i]);
        if (entry == nullptr || entry->gpuUploaded || entry->mesh.vertices.empty() ||
            entry->mesh.indices.empty())
        {
            continue;
        }
        const uint32_t vbBytes =
            uint32_t(entry->mesh.vertices.size() * sizeof(DioramaWorldVertex));
        const uint32_t ibBytes = uint32_t(entry->mesh.indices.size() * sizeof(uint32_t));
        const uint32_t vbOff = Align16U32(totalStagingBytes);
        const uint32_t ibOff = Align16U32(vbOff + vbBytes);
        totalStagingBytes = Align16U32(ibOff + ibBytes);

        PendingUploadItem item;
        item.key = m_pendingUploadKeys[i];
        item.vbOffset = vbOff;
        item.vbBytes = vbBytes;
        item.ibOffset = ibOff;
        item.ibBytes = ibBytes;
        items.push_back(item);
    }

    m_pendingUploadKeys.clear();
    m_pendingUploadSet.clear();
    if (items.empty() || totalStagingBytes == 0u)
    {
        return 0u;
    }

#ifndef XUO_HEADLESS_UNIT_TEST
    if (!EnsureTransferCapacity(device, totalStagingBytes))
    {
        return 0u;
    }

    void *mapped = SDL_MapGPUTransferBuffer(device, m_transferBuffer, true);
    if (mapped == nullptr)
    {
        Error(Renderer, "DioramaWorldPass: SDL_MapGPUTransferBuffer failed: %s", SDL_GetError());
        return 0u;
    }
    uint8_t *dstBytes = static_cast<uint8_t *>(mapped);

    for (size_t i = 0u; i < items.size(); ++i)
    {
        const DioramaCachedChunk *entry = m_cache.FindConst(items[i].key);
        if (entry == nullptr)
        {
            continue;
        }
        std::memcpy(dstBytes + items[i].vbOffset, entry->mesh.vertices.data(), items[i].vbBytes);
        std::memcpy(dstBytes + items[i].ibOffset, entry->mesh.indices.data(), items[i].ibBytes);
    }
    SDL_UnmapGPUTransferBuffer(device, m_transferBuffer);

    uint32_t uploadedCount = 0u;
    for (size_t i = 0u; i < items.size(); ++i)
    {
        const PendingUploadItem &item = items[i];
        DioramaCachedChunk *entry = m_cache.FindAndTouch(item.key, m_frameIndex);
        if (entry == nullptr)
        {
            continue;
        }

        DioramaChunkGpuBuffers *existingGpu =
            static_cast<DioramaChunkGpuBuffers *>(entry->gpuUserHandle);
        if (existingGpu != nullptr && existingGpu->vb != nullptr && existingGpu->ib != nullptr &&
            existingGpu->vbCapacity >= item.vbBytes && existingGpu->ibCapacity >= item.ibBytes)
        {
            SDL_GPUTransferBufferLocation vbSrc = {};
            vbSrc.transfer_buffer = m_transferBuffer;
            vbSrc.offset = item.vbOffset;
            SDL_GPUBufferRegion vbDst = {};
            vbDst.buffer = existingGpu->vb;
            vbDst.offset = 0u;
            vbDst.size = item.vbBytes;
            SDL_UploadToGPUBuffer(copyPass, &vbSrc, &vbDst, true);

            SDL_GPUTransferBufferLocation ibSrc = {};
            ibSrc.transfer_buffer = m_transferBuffer;
            ibSrc.offset = item.ibOffset;
            SDL_GPUBufferRegion ibDst = {};
            ibDst.buffer = existingGpu->ib;
            ibDst.offset = 0u;
            ibDst.size = item.ibBytes;
            SDL_UploadToGPUBuffer(copyPass, &ibSrc, &ibDst, true);

            existingGpu->vbBytes = item.vbBytes;
            existingGpu->ibBytes = item.ibBytes;
            existingGpu->vertexCount = static_cast<uint32_t>(entry->mesh.vertices.size());
            existingGpu->opaqueIndexCount = entry->mesh.opaqueIndexCount;
            existingGpu->shadowProxyIndexOffset = entry->mesh.shadowProxyIndexOffset;
            existingGpu->shadowProxyIndexCount = entry->mesh.shadowProxyIndexCount;

            m_cache.SetChunkGpuState(
                item.key,
                existingGpu,
                uint64_t(existingGpu->vbCapacity) + uint64_t(existingGpu->ibCapacity),
                true);
            ++uploadedCount;
            continue;
        }

        SDL_GPUBufferCreateInfo vbInfo = {};
        vbInfo.usage = SDL_GPU_BUFFERUSAGE_VERTEX;
        vbInfo.size = item.vbBytes;
        SDL_GPUBuffer *vb = SDL_CreateGPUBuffer(device, &vbInfo);

        SDL_GPUBufferCreateInfo ibInfo = {};
        ibInfo.usage = SDL_GPU_BUFFERUSAGE_INDEX;
        ibInfo.size = item.ibBytes;
        SDL_GPUBuffer *ib = SDL_CreateGPUBuffer(device, &ibInfo);

        if (vb == nullptr || ib == nullptr)
        {
            if (vb != nullptr)
            {
                SDL_ReleaseGPUBuffer(device, vb);
            }
            if (ib != nullptr)
            {
                SDL_ReleaseGPUBuffer(device, ib);
            }
            Error(
                Renderer,
                "DioramaWorldPass: SDL_CreateGPUBuffer(vb=%u ib=%u) failed: %s",
                item.vbBytes,
                item.ibBytes,
                SDL_GetError());
            continue;
        }

        SDL_GPUTransferBufferLocation vbSrc = {};
        vbSrc.transfer_buffer = m_transferBuffer;
        vbSrc.offset = item.vbOffset;
        SDL_GPUBufferRegion vbDst = {};
        vbDst.buffer = vb;
        vbDst.offset = 0u;
        vbDst.size = item.vbBytes;
        SDL_UploadToGPUBuffer(copyPass, &vbSrc, &vbDst, false);

        SDL_GPUTransferBufferLocation ibSrc = {};
        ibSrc.transfer_buffer = m_transferBuffer;
        ibSrc.offset = item.ibOffset;
        SDL_GPUBufferRegion ibDst = {};
        ibDst.buffer = ib;
        ibDst.offset = 0u;
        ibDst.size = item.ibBytes;
        SDL_UploadToGPUBuffer(copyPass, &ibSrc, &ibDst, false);

        ReleaseChunkGpuBuffers(*entry);

        DioramaChunkGpuBuffers *gpu = new DioramaChunkGpuBuffers();
        gpu->vb = vb;
        gpu->ib = ib;
        gpu->vbBytes = item.vbBytes;
        gpu->ibBytes = item.ibBytes;
        gpu->vbCapacity = item.vbBytes;
        gpu->ibCapacity = item.ibBytes;
        gpu->vertexCount = static_cast<uint32_t>(entry->mesh.vertices.size());
        gpu->opaqueIndexCount = entry->mesh.opaqueIndexCount;
        gpu->shadowProxyIndexOffset = entry->mesh.shadowProxyIndexOffset;
        gpu->shadowProxyIndexCount = entry->mesh.shadowProxyIndexCount;

        m_cache.SetChunkGpuState(
            item.key, gpu, uint64_t(item.vbBytes) + uint64_t(item.ibBytes), true);
        ++uploadedCount;
    }

    if (uploadedCount > 0u)
    {
        m_activeDrawListDirty = true;
    }
    return uploadedCount;
#else
    uint32_t uploadedCount = 0u;
    for (size_t i = 0u; i < items.size(); ++i)
    {
        const PendingUploadItem &item = items[i];
        DioramaCachedChunk *entry = m_cache.FindAndTouch(item.key, m_frameIndex);
        if (entry == nullptr)
        {
            continue;
        }
        m_cache.SetChunkGpuState(
            item.key, nullptr, uint64_t(item.vbBytes) + uint64_t(item.ibBytes), true);
        ++uploadedCount;
    }
    if (uploadedCount > 0u)
    {
        m_activeDrawListDirty = true;
    }
    return uploadedCount;
#endif
}

void DioramaWorldPass::RebuildActiveDrawList()
{
    m_activeDrawChunks.clear();
    m_activeDrawChunks.reserve(m_visibleKeys.size());

    for (size_t i = 0u; i < m_visibleKeys.size(); ++i)
    {
        const DioramaCachedChunk *entry = m_cache.FindConst(m_visibleKeys[i]);
        if (entry == nullptr || !entry->gpuUploaded)
        {
            continue;
        }
        const DioramaChunkGpuBuffers *gpu =
            static_cast<const DioramaChunkGpuBuffers *>(entry->gpuUserHandle);
        if (gpu == nullptr || gpu->vb == nullptr || gpu->ib == nullptr ||
            gpu->opaqueIndexCount == 0u)
        {
            continue;
        }

        DioramaGpuChunkDrawRef ref;
        ref.key = entry->key;
        ref.vertexBuffer = gpu->vb;
        ref.indexBuffer = gpu->ib;
        ref.vertexCount = gpu->vertexCount;
        ref.opaqueIndexCount = gpu->opaqueIndexCount;
        ref.shadowProxyIndexOffset = gpu->shadowProxyIndexOffset;
        ref.shadowProxyIndexCount = gpu->shadowProxyIndexCount;
        ref.aabbMin[0] = entry->mesh.aabbMin[0];
        ref.aabbMin[1] = entry->mesh.aabbMin[1];
        ref.aabbMin[2] = entry->mesh.aabbMin[2];
        ref.aabbMax[0] = entry->mesh.aabbMax[0];
        ref.aabbMax[1] = entry->mesh.aabbMax[1];
        ref.aabbMax[2] = entry->mesh.aabbMax[2];
        m_activeDrawChunks.push_back(ref);
    }
    m_activeDrawListDirty = false;
}

void DioramaWorldPass::RefreshActiveDrawList()
{
    if (m_activeDrawListDirty)
    {
        RebuildActiveDrawList();
    }
}

bool DioramaWorldPass::Execute(
    SDL_GPUDevice *device,
    SDL_GPUCommandBuffer *cmdBuf,
    const DioramaGBuffer &gbuffer,
    const DioramaOrthoCameraState &cam,
    float worldDepthRef,
    float timeSeconds)
{
    m_lastFrameDrawCalls = 0u;
    m_lastFrameTriangles = 0u;

    if (!m_initialized || device == nullptr || cmdBuf == nullptr || !gbuffer.IsAllocated())
    {
        return false;
    }

    const uint32_t width = gbuffer.GetWidth();
    const uint32_t height = gbuffer.GetHeight();
    if (width == 0u || height == 0u)
    {
        return false;
    }

#ifndef XUO_HEADLESS_UNIT_TEST
    if (m_pipeline == nullptr)
    {
        return false;
    }

    // Copy-Before-Render guarantee: if any dirty chunks were submitted after the
    // Phase 1 copy pass (e.g., during warm-up), upload them strictly before
    // beginning the 4-MRT G-Buffer render pass.
    if (HasPendingGpuUploads())
    {
        SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmdBuf);
        if (cp != nullptr)
        {
            UploadDirtyChunks(device, cp);
            SDL_EndGPUCopyPass(cp);
        }
    }

    if (m_activeDrawListDirty)
    {
        RebuildActiveDrawList();
    }

    SDL_GPUColorTargetInfo colorTargets[kDioramaGBufferGeometryMrtCount] = {};
    const uint32_t colorCount = gbuffer.FillGeometryColorTargets(colorTargets, true);
    if (colorCount != kDioramaGBufferGeometryMrtCount)
    {
        return false;
    }
    SDL_GPUDepthStencilTargetInfo depthTarget = gbuffer.MakeDepthTarget(true);

    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmdBuf, colorTargets, colorCount, &depthTarget);
    if (pass == nullptr)
    {
        Error(
            Renderer,
            "DioramaWorldPass: SDL_BeginGPURenderPass(4-MRT + D32F) failed: %s",
            SDL_GetError());
        return false;
    }

    const SDL_GPUViewport vp = { 0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f };
    const SDL_Rect scissor = { 0, 0, int(width), int(height) };
    SDL_SetGPUViewport(pass, &vp);
    SDL_SetGPUScissor(pass, &scissor);

    if (!m_activeDrawChunks.empty())
    {
        SDL_BindGPUGraphicsPipeline(pass, m_pipeline);

        const glm::mat4 vpMat = DioramaMotion_BuildOrthoViewProj(cam);
        DioramaWorldVertexGpuUniforms vu = {};
        std::memcpy(vu.viewProj, glm::value_ptr(vpMat), sizeof(vu.viewProj));
        vu.depthAndTime[0] = worldDepthRef;
        vu.depthAndTime[1] = timeSeconds;
        vu.depthAndTime[2] = float(cam.nearZ);
        vu.depthAndTime[3] = float(cam.farZ);
        vu.cutawayAndFlags[0] = float(cam.maxDrawZ);
        vu.cutawayAndFlags[1] = cam.noDrawRoof ? 1.0f : 0.0f;
        vu.cutawayAndFlags[2] = 0.0f;
        vu.cutawayAndFlags[3] = 0.0f;
        SDL_PushGPUVertexUniformData(cmdBuf, 0u, &vu, uint32_t(sizeof(vu)));

        DioramaWorldFragmentGpuUniforms fu = {};
        fu.timeAndTuning[0] = timeSeconds;
        fu.timeAndTuning[1] = 1.0f;
        fu.timeAndTuning[2] = 1.0f;
        fu.timeAndTuning[3] = 0.0f;
        SDL_PushGPUFragmentUniformData(cmdBuf, 0u, &fu, uint32_t(sizeof(fu)));

        // Compute world-pixel orthographic camera frustum bounds matching
        // DioramaMotion_BuildOrthoViewProj(cam) so off-screen shadow-margin chunks
        // stay in m_activeDrawChunks for ShadowMapPass without burning G-Buffer draws.
        const float vpW = (cam.viewportWidth > 0) ? float(cam.viewportWidth) : 1.0f;
        const float vpH = (cam.viewportHeight > 0) ? float(cam.viewportHeight) : 1.0f;
        const float leftBase = float(cam.viewportX);
        const float topBase = float(cam.viewportY);
        const float rightBase = leftBase + vpW;
        const float bottomBase = topBase + vpH;
        const float scale = (std::fabs(cam.sceneScale) > 1e-4f) ? cam.sceneScale : 1.0f;
        const float scaledRight = rightBase * scale;
        const float scaledLeft = leftBase * scale - (scaledRight - rightBase);
        const float scaledBottom = bottomBase * scale;
        const float scaledTop = topBase * scale - (scaledBottom - bottomBase);
        const bool validScaled = (std::fabs(scaledRight - scaledLeft) >= 1e-3f &&
                                  std::fabs(scaledBottom - scaledTop) >= 1e-3f);
        const float cullPad = 64.0f;
        const float viewMinX =
            (validScaled ? std::min(scaledLeft, scaledRight) : leftBase) + cam.worldOriginPxX -
            cullPad;
        const float viewMaxX =
            (validScaled ? std::max(scaledLeft, scaledRight) : rightBase) + cam.worldOriginPxX +
            cullPad;
        const float viewMinY =
            (validScaled ? std::min(scaledTop, scaledBottom) : topBase) + cam.worldOriginPxY -
            cullPad;
        const float viewMaxY =
            (validScaled ? std::max(scaledTop, scaledBottom) : bottomBase) + cam.worldOriginPxY +
            cullPad;

        for (size_t i = 0u; i < m_activeDrawChunks.size(); ++i)
        {
            const DioramaGpuChunkDrawRef &chunk = m_activeDrawChunks[i];
            if (chunk.aabbMax[0] >= chunk.aabbMin[0] && chunk.aabbMax[1] >= chunk.aabbMin[1])
            {
                if (chunk.aabbMax[0] < viewMinX || chunk.aabbMin[0] > viewMaxX ||
                    chunk.aabbMax[1] < viewMinY || chunk.aabbMin[1] > viewMaxY)
                {
                    continue;
                }
            }

            SDL_GPUBufferBinding vbBind = {};
            vbBind.buffer = chunk.vertexBuffer;
            vbBind.offset = 0u;
            SDL_BindGPUVertexBuffers(pass, 0u, &vbBind, 1u);

            SDL_GPUBufferBinding ibBind = {};
            ibBind.buffer = chunk.indexBuffer;
            ibBind.offset = 0u;
            SDL_BindGPUIndexBuffer(pass, &ibBind, SDL_GPU_INDEXELEMENTSIZE_32BIT);

            SDL_DrawGPUIndexedPrimitives(pass, chunk.opaqueIndexCount, 1u, 0u, 0, 0u);
            ++m_lastFrameDrawCalls;
            m_lastFrameTriangles += chunk.opaqueIndexCount / 3u;
        }
    }

    SDL_EndGPURenderPass(pass);
    return true;
#else
    (void)cam;
    (void)worldDepthRef;
    (void)timeSeconds;
    return true;
#endif
}
