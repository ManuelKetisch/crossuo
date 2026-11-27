// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <unordered_map>
#include <vector>

#include "DioramaMaterialTable.h"

// ---------------------------------------------------------------------------
// MOD-040 / ADR-006: Procedural 3D Isometric Diorama World Mesh Builder & LRU Cache
//
// Pure C++14 module (zero SDL3 or FileManager/MulStruct dependencies; safe
// under XUO_HEADLESS_UNIT_TEST):
//   - 8x8 tile chunked orthographic mesh generator (map*.mul terrain quads
//     with smooth corner heights + vertical cliff skirt extrusion on steep Z
//     deltas, plus statics*.mul & CMultiObject curated architectural templates,
//     oriented PBR cards, and proxy shadow volumes).
//   - Roof cutaway (MaxDrawZ / g_NoDrawRoof) filtering.
//   - Explicit RSK-12 upright sprite non-clipping & foot-plane depth bias math.
//   - Strict <= 256 MB CPU+GPU LRU chunk cache with 0 B allocated when inactive.
// ---------------------------------------------------------------------------

static constexpr int32_t kDioramaChunkTiles = 8;
static constexpr int32_t kDioramaCliffSkirtThresholdZ = 6; // >= 6 UO Z units (24px drop)
static constexpr uint64_t kDioramaChunkCacheMaxBudgetBytes = 256ull * 1024ull * 1024ull;

// Bitflags stored in DioramaWorldVertex::materialFlags.
static constexpr uint32_t kDioramaVertexFlag_None        = 0u;
static constexpr uint32_t kDioramaVertexFlag_Roof        = 1u << 0;
static constexpr uint32_t kDioramaVertexFlag_Wall        = 1u << 1;
static constexpr uint32_t kDioramaVertexFlag_Water       = 1u << 2;
static constexpr uint32_t kDioramaVertexFlag_Foliage     = 1u << 3;
static constexpr uint32_t kDioramaVertexFlag_CastsShadow = 1u << 4;
static constexpr uint32_t kDioramaVertexFlag_ProxyShadow = 1u << 5;
static constexpr uint32_t kDioramaVertexFlag_CliffSkirt  = 1u << 6;
static constexpr uint32_t kDioramaVertexFlag_Doorway     = 1u << 7;
static constexpr uint32_t kDioramaVertexFlag_Emissive    = 1u << 8;

// Compact 64-byte cache-aligned packed diorama vertex (matches diorama_world.metal).
struct DioramaWorldVertex
{
    float pos[3];           // worldPxX, worldPxY, isoDepthKey (camera-independent)
    float normal[3];        // world-space unit normal
    float uv[2];            // local surface UV
    uint32_t albedoRgba;    // packed RGBA8_UNORM (R=bits 0..7, G=8..15, B=16..23, A=24..31)
    uint32_t ormRgba;       // packed RGBA8_UNORM (R=AO, G=Roughness, B=Metallic, A=Wetness)
    float emissive[4];      // rgb = linear HDR emissive radiance, a = shadingClass [0..3]
    float worldZ;           // raw UO tile Z elevation
    uint32_t materialFlags; // kDioramaVertexFlag_* bitmask
};
static_assert(sizeof(DioramaWorldVertex) == 64u, "DioramaWorldVertex must stay 64 bytes");

struct DioramaChunkKey
{
    uint8_t mapIndex = 0u;
    int32_t blockX = 0;
    int32_t blockY = 0;

    bool operator==(const DioramaChunkKey &other) const
    {
        return mapIndex == other.mapIndex && blockX == other.blockX && blockY == other.blockY;
    }
};

struct DioramaChunkKeyHash
{
    size_t operator()(const DioramaChunkKey &k) const
    {
        uint64_t h = (uint64_t(k.mapIndex) << 48u) ^ (uint64_t(uint32_t(k.blockX)) << 24u) ^
                     uint64_t(uint32_t(k.blockY));
        h ^= h >> 33u;
        h *= 0xff51afd7ed558ccdull;
        h ^= h >> 33u;
        h *= 0xc4ceb9fe1a85ec53ull;
        h ^= h >> 33u;
        return static_cast<size_t>(h);
    }
};

struct DioramaLandCell
{
    uint16_t tileId = 0u;
    uint64_t tileFlags = 0ull;
    int8_t z = 0;      // North/top corner (tileX, tileY)
    int8_t zX1 = 0;    // East/right corner (tileX + 1, tileY)
    int8_t zY1 = 0;    // West/left corner (tileX, tileY + 1)
    int8_t zX1Y1 = 0;  // South/bottom corner (tileX + 1, tileY + 1)
    bool ignored = false;
    bool hasBaseColor = false;
    float baseColorRgb[3] = { 0.0f, 0.0f, 0.0f };
    char nameHint[24] = {};
};

struct DioramaStaticInstance
{
    uint8_t localX = 0u; // 0..7 within chunk
    uint8_t localY = 0u; // 0..7 within chunk
    int8_t z = 0;
    uint16_t graphic = 0u;
    uint64_t tileFlags = 0ull;
    uint8_t height = 0u;
    uint16_t hue = 0u;
    bool isMulti = false;
    bool hasBaseColor = false;
    float baseColorRgb[3] = { 0.0f, 0.0f, 0.0f };
    char nameHint[24] = {};
};

struct DioramaChunkInput
{
    DioramaChunkKey key;
    int32_t maxDrawZ = 127;
    bool noDrawRoof = false;
    uint32_t contentSignature = 0u;
    DioramaLandCell land[kDioramaChunkTiles][kDioramaChunkTiles];
    std::vector<DioramaStaticInstance> statics;
};

struct DioramaChunkMeshData
{
    std::vector<DioramaWorldVertex> vertices;
    std::vector<uint32_t> indices;

    // Indices [0 .. opaqueIndexCount) are primary G-Buffer geometry.
    // Indices [shadowProxyIndexOffset .. shadowProxyIndexOffset + shadowProxyIndexCount)
    // are compact proxy shadow volumes for trees/props (consumed by MOD-041 ShadowMapPass).
    uint32_t opaqueIndexCount = 0u;
    uint32_t shadowProxyIndexOffset = 0u;
    uint32_t shadowProxyIndexCount = 0u;

    uint32_t terrainQuadCount = 0u;
    uint32_t cliffSkirtQuadCount = 0u;
    uint32_t architecturalMeshCount = 0u;
    uint32_t roofSkippedCount = 0u;
    uint32_t cutawaySkippedCount = 0u;

    float aabbMin[3] = { 0.0f, 0.0f, 0.0f };
    float aabbMax[3] = { 0.0f, 0.0f, 0.0f };

    uint64_t ComputeCpuBytes() const
    {
        return uint64_t(vertices.size()) * uint64_t(sizeof(DioramaWorldVertex)) +
               uint64_t(indices.size()) * uint64_t(sizeof(uint32_t));
    }

    uint64_t ComputeGpuBytes() const
    {
        return ComputeCpuBytes();
    }

    void Clear()
    {
        std::vector<DioramaWorldVertex>().swap(vertices);
        std::vector<uint32_t>().swap(indices);
        opaqueIndexCount = 0u;
        shadowProxyIndexOffset = 0u;
        shadowProxyIndexCount = 0u;
        terrainQuadCount = 0u;
        cliffSkirtQuadCount = 0u;
        architecturalMeshCount = 0u;
        roofSkippedCount = 0u;
        cutawaySkippedCount = 0u;
        aabbMin[0] = aabbMin[1] = aabbMin[2] = 0.0f;
        aabbMax[0] = aabbMax[1] = aabbMax[2] = 0.0f;
    }
};

// Pure CPU mesh generation for one 8x8 tile chunk.
void DioramaWorldMesh_BuildChunk(
    const DioramaChunkInput &input, DioramaChunkMeshData *outMesh);

// Packs normalized RGBA floats [0..1] into little-endian RGBA8_UNORM uint32.
uint32_t DioramaWorldMesh_PackRGBA8(float r, float g, float b, float a);

// Decodes CLandObject::m_Rect.h (= zEast * 4 + 1) back to signed UO Z without
// negative-integer truncation bias (e.g. z=-5 -> rectH=-19 -> -5).
int8_t DioramaWorldMesh_DecodeStretchedEastZ(int32_t rectH);

// ---------------------------------------------------------------------------
// Explicit RSK-12 Upright Sprite Non-Clipping & Foot-Plane Depth Bias Rules
// ---------------------------------------------------------------------------
struct DioramaFootPlaneBiasResult
{
    float baseDepthKey = 0.0f;
    float slopeClearanceBias = 0.0f;
    float wallClearanceBias = 0.0f;
    float finalDepthKey = 0.0f;
    float footPlaneWorldYOffsetPx = 0.0f;
};

// Computes conservative forward orthographic depth clearance for an upright
// 2D/HD character, mobile, or tree sprite composited over sloped 3D terrain
// and adjacent extruded walls/doorways (ADR-006 §3 #3 / RSK-12).
DioramaFootPlaneBiasResult DioramaWorldMesh_ComputeUprightSpriteFootPlaneBias(
    int32_t tileX,
    int32_t tileY,
    float worldZ,
    float localTerrainSlopeZ,
    bool adjacentSouthEastWall,
    float worldDepthRef);

// Determines whether an upright sprite should be occluded by an extruded wall
// tile. Doorways NEVER clip walking mobiles; walls behind or on the sprite's
// own diagonal stay behind via foot-plane clearance bias.
bool DioramaWorldMesh_ShouldClipAgainstDioramaWall(
    int32_t spriteTileX,
    int32_t spriteTileY,
    float spriteZ,
    int32_t wallTileX,
    int32_t wallTileY,
    float wallBaseZ,
    float wallTopZ,
    bool isDoorway);

// ---------------------------------------------------------------------------
// Strict <= 256 MB CPU+GPU LRU Chunk Cache (0 B when inactive)
// ---------------------------------------------------------------------------
struct DioramaCachedChunk
{
    DioramaChunkKey key;
    DioramaChunkMeshData mesh;
    uint64_t cpuBytes = 0ull;
    uint64_t gpuBytes = 0ull;
    uint64_t lastUsedFrame = 0ull;
    int32_t builtMaxDrawZ = 127;
    bool builtNoDrawRoof = false;
    uint32_t builtContentSignature = 0u;
    bool dirty = true;
    bool gpuUploaded = false;
    void *gpuUserHandle = nullptr;
};

using DioramaChunkEvictCallback = void (*)(DioramaCachedChunk &chunk, void *userData);

class DioramaChunkCache
{
public:
    explicit DioramaChunkCache(uint64_t maxBudgetBytes = kDioramaChunkCacheMaxBudgetBytes);
    ~DioramaChunkCache();

    DioramaChunkCache(const DioramaChunkCache &) = delete;
    DioramaChunkCache &operator=(const DioramaChunkCache &) = delete;

    void SetEvictCallback(DioramaChunkEvictCallback cb, void *userData);
    void SetMaxBudgetBytes(uint64_t maxBudgetBytes);
    uint64_t GetMaxBudgetBytes() const { return m_maxBudgetBytes; }

    // Finds a cached chunk (updating its LRU timestamp if found).
    DioramaCachedChunk *FindAndTouch(const DioramaChunkKey &key, uint64_t frameIndex);
    const DioramaCachedChunk *FindConst(const DioramaChunkKey &key) const;

    // Inserts or updates a built chunk mesh and evicts LRU entries if total
    // CPU + GPU bytes exceed m_maxBudgetBytes.
    DioramaCachedChunk *InsertOrUpdate(
        const DioramaChunkInput &input,
        DioramaChunkMeshData &&mesh,
        uint64_t frameIndex,
        uint64_t gpuResidentBytes = 0ull);

    // Updates tracked GPU byte footprint for a cached chunk and enforces budget.
    void SetChunkGpuState(
        const DioramaChunkKey &key,
        void *gpuUserHandle,
        uint64_t gpuBytes,
        bool uploaded);

    // Dirty invalidation hooks (map switch, roof cutaway change, multi edit).
    void MarkDirtyForCutaway(int32_t maxDrawZ, bool noDrawRoof);
    void InvalidateChunk(const DioramaChunkKey &key);
    void InvalidateMap(uint8_t mapIndex);
    void InvalidateAll();

    // Releases ALL cached chunks immediately (0 B allocated when RendererTier != 2).
    void ReleaseAll();

    uint64_t GetTotalCpuBytes() const { return m_totalCpuBytes; }
    uint64_t GetTotalGpuBytes() const { return m_totalGpuBytes; }
    uint64_t GetTotalBytes() const { return m_totalCpuBytes + m_totalGpuBytes; }
    size_t GetChunkCount() const { return m_entries.size(); }
    uint64_t GetEvictionCount() const { return m_evictionCount; }

    // Iterates all cached entries (for GPU upload / diagnostics).
    template <typename Fn>
    void ForEachEntry(Fn &&fn)
    {
        for (auto &kv : m_entries)
        {
            fn(kv.second);
        }
    }

private:
    void EnforceBudget(const DioramaChunkKey *protectedKey);
    void EvictEntry(const DioramaChunkKey &key);

    std::unordered_map<DioramaChunkKey, DioramaCachedChunk, DioramaChunkKeyHash> m_entries;
    uint64_t m_maxBudgetBytes;
    uint64_t m_totalCpuBytes;
    uint64_t m_totalGpuBytes;
    uint64_t m_evictionCount;
    DioramaChunkEvictCallback m_evictCb;
    void *m_evictUserData;
};
