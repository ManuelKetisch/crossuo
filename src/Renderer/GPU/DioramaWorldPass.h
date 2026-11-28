// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <unordered_set>
#include <vector>
#include <SDL3/SDL_gpu.h>

#include "DioramaGBuffer.h"
#include "DioramaWorldMesh.h"
#include "MotionVectorPass.h"

// ---------------------------------------------------------------------------
// MOD-040 / ADR-006: Tier B 4-MRT Diorama World Geometry Pass
//
// Renders 8x8 chunked orthographic 3D terrain, cliff skirts, architectural
// extrusions, and oriented PBR cards into MOD-039's DioramaGBuffer targets:
//   color[0] Albedo      (R8G8B8A8_UNORM)
//   color[1] WorldNormal (R10G10B10A2_UNORM)
//   color[2] ORM         (R8G8B8A8_UNORM)
//   color[3] Emissive    (R16G16B16A16_FLOAT)
//   depth    Depth       (D32_FLOAT)
//
// Guarantees:
//   - Lazy allocation: 0 B GPU/CPU memory when RendererTier != 2.
//   - Copy-Before-Render hoisting: all vertex/index uploads happen inside an
//     SDL_GPUCopyPass strictly before SDL_BeginGPURenderPass.
//   - Shared GPU chunk accessors (GetActiveDrawChunks) so MOD-041 ShadowMapPass
//     can reuse the exact active chunk VB/IB buffers without duplicating meshes.
// ---------------------------------------------------------------------------

struct DioramaGpuChunkDrawRef
{
    DioramaChunkKey key;
    SDL_GPUBuffer *vertexBuffer = nullptr;
    SDL_GPUBuffer *indexBuffer = nullptr;
    uint32_t vertexCount = 0u;
    uint32_t opaqueIndexCount = 0u;
    uint32_t shadowProxyIndexOffset = 0u;
    uint32_t shadowProxyIndexCount = 0u;
    float aabbMin[3] = { 0.0f, 0.0f, 0.0f };
    float aabbMax[3] = { 0.0f, 0.0f, 0.0f };
};

class DioramaWorldPass
{
public:
    DioramaWorldPass();
    ~DioramaWorldPass();

    DioramaWorldPass(const DioramaWorldPass &) = delete;
    DioramaWorldPass &operator=(const DioramaWorldPass &) = delete;

    // Lazily initializes shaders and the 4-MRT + D32_FLOAT graphics pipeline.
    bool Init(SDL_GPUDevice *device);

    // Releases pipeline, transfer buffer, and ALL cached chunk CPU+GPU buffers (0 B).
    void Shutdown(SDL_GPUDevice *device);

    // Releases ALL cached chunk CPU+GPU buffers while optionally keeping or dropping pipeline.
    void ReleaseAllResources(SDL_GPUDevice *device);

    bool IsReady() const { return m_initialized; }

    // Per-frame visible chunk collection (called from GameScreen when RendererTier == 2).
    void BeginVisibleChunkSet(uint8_t mapIndex, int32_t maxDrawZ, bool noDrawRoof);
    bool NeedsChunkBuild(const DioramaChunkKey &key, uint32_t contentSignature);
    void SubmitChunk(const DioramaChunkInput &input);
    void EndVisibleChunkSet();

    void InvalidateMap(uint8_t mapIndex);
    void InvalidateAllChunks();

    // Copy-Before-Render hoisting: uploads all dirty chunks inside an active SDL_GPUCopyPass.
    bool HasPendingGpuUploads() const { return !m_pendingUploadKeys.empty(); }
    uint32_t UploadDirtyChunks(SDL_GPUDevice *device, SDL_GPUCopyPass *copyPass);

    // Executes the 4-MRT + D32_FLOAT G-Buffer geometry render pass.
    // If any dirty chunks were not yet uploaded, issues a copy pass strictly before
    // beginning the render pass.
    bool Execute(
        SDL_GPUDevice *device,
        SDL_GPUCommandBuffer *cmdBuf,
        const DioramaGBuffer &gbuffer,
        const DioramaOrthoCameraState &cam,
        float worldDepthRef,
        float timeSeconds);

    // Read-only active chunk GPU buffer accessors for MOD-041 ShadowMapPass reuse.
    void RefreshActiveDrawList();
    const std::vector<DioramaGpuChunkDrawRef> &GetActiveDrawChunks() const
    {
        return m_activeDrawChunks;
    }

    uint64_t GetTotalCacheBytes() const { return m_cache.GetTotalBytes(); }
    uint64_t GetCpuCacheBytes() const { return m_cache.GetTotalCpuBytes(); }
    uint64_t GetGpuCacheBytes() const { return m_cache.GetTotalGpuBytes(); }
    size_t GetCachedChunkCount() const { return m_cache.GetChunkCount(); }
    size_t GetActiveDrawChunkCount() const { return m_activeDrawChunks.size(); }
    uint64_t GetEvictionCount() const { return m_cache.GetEvictionCount(); }
    uint32_t GetLastFrameDrawCalls() const { return m_lastFrameDrawCalls; }
    uint32_t GetLastFrameTriangles() const { return m_lastFrameTriangles; }

private:
    static void OnChunkEvicted(DioramaCachedChunk &chunk, void *userData);
    void ReleaseChunkGpuBuffers(DioramaCachedChunk &chunk);
    bool EnsureTransferCapacity(SDL_GPUDevice *device, uint32_t requiredBytes);
    void RebuildActiveDrawList();

    SDL_GPUDevice *m_boundDevice;
    SDL_GPUShader *m_vs;
    SDL_GPUShader *m_fs;
    SDL_GPUGraphicsPipeline *m_pipeline;
    SDL_GPUTransferBuffer *m_transferBuffer;
    uint32_t m_transferCapacity;
    bool m_initialized;

    DioramaChunkCache m_cache;
    uint64_t m_frameIndex;
    int32_t m_lastMapIndex;
    int32_t m_lastMaxDrawZ;
    bool m_lastNoDrawRoof;

    std::vector<DioramaChunkKey> m_visibleKeys;
    std::vector<DioramaChunkKey> m_prevVisibleKeys;
    std::vector<DioramaChunkKey> m_pendingUploadKeys;
    std::unordered_set<DioramaChunkKey, DioramaChunkKeyHash> m_pendingUploadSet;
    std::vector<DioramaGpuChunkDrawRef> m_activeDrawChunks;
    bool m_activeDrawListDirty;
    uint32_t m_lastFrameDrawCalls;
    uint32_t m_lastFrameTriangles;
};
