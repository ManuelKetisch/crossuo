// SPDX-License-Identifier: AGPL-3.0-or-later

#include <cmath>
#include <cstdio>
#include <cstring>

#include "Renderer/GPU/DioramaMaterialTable.h"
#include "Renderer/GPU/DioramaWorldMesh.h"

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

static DioramaChunkInput MakeFlatGrassChunk(uint8_t mapIdx, int32_t bx, int32_t by, int8_t z)
{
    DioramaChunkInput input;
    input.key = { mapIdx, bx, by };
    input.maxDrawZ = 127;
    input.noDrawRoof = false;
    input.contentSignature = 1u;
    for (int lx = 0; lx < kDioramaChunkTiles; ++lx)
    {
        for (int ly = 0; ly < kDioramaChunkTiles; ++ly)
        {
            DioramaLandCell &c = input.land[lx][ly];
            c.tileId = 0x0003u; // Grass
            c.tileFlags = 0ull;
            c.z = z;
            c.zX1 = z;
            c.zY1 = z;
            c.zX1Y1 = z;
            c.ignored = false;
        }
    }
    return input;
}

void TestMaterialClassification()
{
    // 1. Water land tile
    const DioramaMaterialParams waterLand =
        DioramaMaterialTable_ClassifyLand(0x00A8u, kDioramaTileFlag_Wet, "water");
    EXPECT_TRUE(waterLand.materialClass == DioramaMaterialClass::Water);
    EXPECT_TRUE(waterLand.isWater);
    EXPECT_TRUE(waterLand.roughness < 0.20f);
    EXPECT_TRUE(waterLand.wetness > 0.90f);
    EXPECT_TRUE(waterLand.shadingClass == kDioramaShadingClass_Water);
    EXPECT_TRUE(waterLand.extrusionTemplate == DioramaExtrusionTemplate::TerrainQuad);

    // 2. Lava land tile (HDR emissive)
    const DioramaMaterialParams lavaLand =
        DioramaMaterialTable_ClassifyLand(0x01F4u, 0ull, "lava");
    EXPECT_TRUE(lavaLand.materialClass == DioramaMaterialClass::Lava);
    EXPECT_TRUE(lavaLand.isLavaOrFire);
    EXPECT_TRUE(lavaLand.emissiveIntensity > 1.5f);
    EXPECT_TRUE(lavaLand.emissiveColor[0] > 1.5f);
    EXPECT_TRUE(lavaLand.shadingClass == kDioramaShadingClass_Emissive);

    // 3. Snow / Sand / Stone / Wood / Dirt / Grass land classification
    EXPECT_TRUE(
        DioramaMaterialTable_ClassifyLand(0x011Au, 0ull, "snow").materialClass ==
        DioramaMaterialClass::Snow);
    EXPECT_TRUE(
        DioramaMaterialTable_ClassifyLand(0x0016u, 0ull, "sand").materialClass ==
        DioramaMaterialClass::Sand);
    EXPECT_TRUE(
        DioramaMaterialTable_ClassifyLand(0x021Fu, 0ull, "stone").materialClass ==
        DioramaMaterialClass::Stone);
    EXPECT_TRUE(
        DioramaMaterialTable_ClassifyLand(0x01F0u, 0ull, "wood planks").materialClass ==
        DioramaMaterialClass::Wood);
    EXPECT_TRUE(
        DioramaMaterialTable_ClassifyLand(0x0071u, 0ull, "dirt").materialClass ==
        DioramaMaterialClass::Dirt);
    EXPECT_TRUE(
        DioramaMaterialTable_ClassifyLand(0x0003u, 0ull, "grass").materialClass ==
        DioramaMaterialClass::Grass);

    // 4. Static fire/brazier (LightSource -> HDR emissive)
    const DioramaMaterialParams brazier = DioramaMaterialTable_ClassifyStatic(
        0x0E31u, kDioramaTileFlag_LightSource, 8u, false, 0u, "brazier");
    EXPECT_TRUE(brazier.materialClass == DioramaMaterialClass::Lava);
    EXPECT_TRUE(brazier.isLavaOrFire);
    EXPECT_TRUE(brazier.emissiveIntensity > 1.5f);
    EXPECT_TRUE(brazier.castsShadow);

    // 5. Foliage/trees (OrientedPbrCard + shadow caster)
    const DioramaMaterialParams tree = DioramaMaterialTable_ClassifyStatic(
        0x0CCAu, kDioramaTileFlag_Foliage, 20u, false, 0u, "tree leaves");
    EXPECT_TRUE(tree.materialClass == DioramaMaterialClass::Foliage);
    EXPECT_TRUE(tree.isFoliage);
    EXPECT_TRUE(tree.castsShadow);
    EXPECT_TRUE(tree.shadingClass == kDioramaShadingClass_Foliage);
    EXPECT_TRUE(tree.extrusionTemplate == DioramaExtrusionTemplate::OrientedPbrCard);

    // 6. Wall, Doorway, Roof, Column, Bridge, Metal, CMultiObject
    const DioramaMaterialParams wall = DioramaMaterialTable_ClassifyStatic(
        0x0026u, kDioramaTileFlag_Wall, 20u, false, 0u, "stone wall");
    EXPECT_TRUE(wall.isWall);
    EXPECT_TRUE(wall.castsShadow);
    EXPECT_TRUE(wall.extrusionTemplate == DioramaExtrusionTemplate::ThinWallNorthWest);

    const DioramaMaterialParams door = DioramaMaterialTable_ClassifyStatic(
        0x0675u, kDioramaTileFlag_Door, 20u, false, 0u, "wooden door");
    EXPECT_TRUE(door.isDoorway);
    EXPECT_TRUE(door.extrusionTemplate == DioramaExtrusionTemplate::DoorwayArchFrame);

    const DioramaMaterialParams roof = DioramaMaterialTable_ClassifyStatic(
        0x05A0u, kDioramaTileFlag_Roof, 4u, false, 0u, "slate roof");
    EXPECT_TRUE(roof.isRoof);
    EXPECT_TRUE(roof.extrusionTemplate == DioramaExtrusionTemplate::RoofSlope);

    const DioramaMaterialParams metalAnvil = DioramaMaterialTable_ClassifyStatic(
        0x0FB0u, kDioramaTileFlag_Impassable, 8u, false, 0u, "iron anvil");
    EXPECT_TRUE(metalAnvil.materialClass == DioramaMaterialClass::Metal);
    EXPECT_TRUE(metalAnvil.metallic > 0.80f);
    EXPECT_TRUE(metalAnvil.roughness < 0.40f);

    const DioramaMaterialParams bridge = DioramaMaterialTable_ClassifyStatic(
        0x071Eu, kDioramaTileFlag_Bridge | kDioramaTileFlag_Surface, 4u, false, 0u, "wood bridge");
    EXPECT_TRUE(bridge.extrusionTemplate == DioramaExtrusionTemplate::BridgeDeck);

    const DioramaMaterialParams multiWall = DioramaMaterialTable_ClassifyStatic(
        0x0026u, kDioramaTileFlag_Wall, 20u, true, 0u, "stone wall");
    EXPECT_TRUE(multiWall.extrusionTemplate == DioramaExtrusionTemplate::MultiHouseBlock);

    // Determinism check
    const DioramaMaterialParams wall2 = DioramaMaterialTable_ClassifyStatic(
        0x0026u, kDioramaTileFlag_Wall, 20u, false, 0u, "stone wall");
    EXPECT_TRUE(std::memcmp(&wall, &wall2, sizeof(wall)) == 0);
}

void TestOrthoTerrainAndCliffSkirts()
{
    // 1. Flat 8x8 grass chunk -> exactly 64 terrain quads, 0 cliff skirts, exact coordinates.
    DioramaChunkInput flat = MakeFlatGrassChunk(0u, 10, 20, 4);
    DioramaChunkMeshData flatMesh;
    DioramaWorldMesh_BuildChunk(flat, &flatMesh);

    EXPECT_TRUE(flatMesh.terrainQuadCount == 64u);
    EXPECT_TRUE(flatMesh.cliffSkirtQuadCount == 0u);
    EXPECT_TRUE(flatMesh.vertices.size() == 64u * 4u);
    EXPECT_TRUE(flatMesh.opaqueIndexCount == 64u * 6u);
    EXPECT_TRUE(flatMesh.indices.size() == flatMesh.opaqueIndexCount);

    // Check first tile (tx=80, ty=160, z=4):
    // centerPxX = (80 - 160) * 22 = -1760, centerPxY = (80 + 160) * 22 = 5280
    // North corner = (-1760, 5280 - 22 - 16) = (-1760, 5242)
    EXPECT_NEAR(flatMesh.vertices[0].pos[0], -1760.0f, 1e-4f);
    EXPECT_NEAR(flatMesh.vertices[0].pos[1], 5242.0f, 1e-4f);
    EXPECT_NEAR(flatMesh.vertices[0].normal[0], 0.0f, 1e-4f);
    EXPECT_NEAR(flatMesh.vertices[0].normal[1], 0.0f, 1e-4f);
    EXPECT_NEAR(flatMesh.vertices[0].normal[2], 1.0f, 1e-4f);
    EXPECT_NEAR(flatMesh.vertices[0].worldZ, 4.0f, 1e-4f);

    // Verify all index bounds and unit normals.
    for (size_t i = 0u; i < flatMesh.indices.size(); ++i)
    {
        EXPECT_TRUE(flatMesh.indices[i] < flatMesh.vertices.size());
    }
    for (size_t i = 0u; i < flatMesh.vertices.size(); ++i)
    {
        const float *n = flatMesh.vertices[i].normal;
        const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        EXPECT_NEAR(len, 1.0f, 1e-3f);
        EXPECT_TRUE(n[2] > 0.0f);
    }

    // 2. Steep cliff terrace (z jumps from 0 to 16) -> vertical cliff skirts extruded
    //    with strictly unit-length normals and clamped to the lower terrace (never below minZ).
    DioramaChunkInput cliff = MakeFlatGrassChunk(0u, 10, 20, 0);
    for (int lx = 0; lx < 4; ++lx)
    {
        for (int ly = 0; ly < 8; ++ly)
        {
            cliff.land[lx][ly].z = 16;
            cliff.land[lx][ly].zX1 = (lx == 3) ? 0 : 16;
            cliff.land[lx][ly].zY1 = 16;
            cliff.land[lx][ly].zX1Y1 = (lx == 3) ? 0 : 16;
        }
    }
    DioramaChunkMeshData cliffMesh;
    DioramaWorldMesh_BuildChunk(cliff, &cliffMesh);

    EXPECT_TRUE(cliffMesh.terrainQuadCount == 64u);
    EXPECT_TRUE(cliffMesh.cliffSkirtQuadCount > 0u);
    bool foundCliffFlag = false;
    for (size_t i = 0u; i < cliffMesh.vertices.size(); ++i)
    {
        const float *n = cliffMesh.vertices[i].normal;
        const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        EXPECT_NEAR(len, 1.0f, 1e-3f);
        if ((cliffMesh.vertices[i].materialFlags & kDioramaVertexFlag_CliffSkirt) != 0u)
        {
            foundCliffFlag = true;
            // Skirt vertices must stay clamped within [0, 16] (never drop below lower terrace Z=0).
            EXPECT_TRUE(cliffMesh.vertices[i].worldZ >= 0.0f && cliffMesh.vertices[i].worldZ <= 16.0f);
        }
    }
    EXPECT_TRUE(foundCliffFlag);

    // 3. Negative-Z stretched land corner decoding (Major #1: m_Rect.h = zBottom * 4 + 1)
    //    must round-trip cleanly across all signed int8 values without truncation-toward-zero bias.
    for (int z = -127; z <= 127; ++z)
    {
        const int32_t encodedRectH = z * 4 + 1;
        EXPECT_TRUE(int(DioramaWorldMesh_DecodeStretchedEastZ(encodedRectH)) == z);
    }
    EXPECT_TRUE(DioramaWorldMesh_DecodeStretchedEastZ(-19) == -5);

    // Negative-Z ocean shoreline / dungeon floor chunk builds cleanly with valid coordinates.
    DioramaChunkInput negZ = MakeFlatGrassChunk(0u, 2, 2, -12);
    negZ.land[0][0].zX1 = -5;
    negZ.land[0][0].zY1 = -12;
    negZ.land[0][0].zX1Y1 = -5;
    DioramaChunkMeshData negZMesh;
    DioramaWorldMesh_BuildChunk(negZ, &negZMesh);
    EXPECT_TRUE(negZMesh.terrainQuadCount == 64u);
    EXPECT_TRUE(negZMesh.cliffSkirtQuadCount > 0u);
    EXPECT_NEAR(negZMesh.vertices[0].worldZ, -12.0f, 1e-4f);
    EXPECT_NEAR(negZMesh.vertices[1].worldZ, -5.0f, 1e-4f);
}

void TestArchitectureTemplatesProxyShadowsAndCutaway()
{
    DioramaChunkInput chunk = MakeFlatGrassChunk(0u, 5, 5, 0);

    // Wall
    DioramaStaticInstance wall;
    wall.localX = 2u;
    wall.localY = 2u;
    wall.z = 0;
    wall.graphic = 0x0026u;
    wall.tileFlags = kDioramaTileFlag_Wall;
    wall.height = 20u;
    chunk.statics.push_back(wall);

    // Hollow Doorway Arch
    DioramaStaticInstance door;
    door.localX = 3u;
    door.localY = 2u;
    door.z = 0;
    door.graphic = 0x0675u;
    door.tileFlags = kDioramaTileFlag_Door;
    door.height = 20u;
    chunk.statics.push_back(door);

    // Column pillar
    DioramaStaticInstance col;
    col.localX = 4u;
    col.localY = 2u;
    col.z = 0;
    col.graphic = 0x00B8u;
    col.tileFlags = kDioramaTileFlag_Wall;
    col.height = 18u;
    std::strncpy(col.nameHint, "marble pillar", sizeof(col.nameHint) - 1u);
    chunk.statics.push_back(col);

    // CMultiObject house wall
    DioramaStaticInstance multiHouse;
    multiHouse.localX = 5u;
    multiHouse.localY = 2u;
    multiHouse.z = 0;
    multiHouse.graphic = 0x0026u;
    multiHouse.tileFlags = kDioramaTileFlag_Wall;
    multiHouse.height = 20u;
    multiHouse.isMulti = true;
    chunk.statics.push_back(multiHouse);

    // Foliage tree (emits oriented PBR card + proxy shadow volume!)
    DioramaStaticInstance tree;
    tree.localX = 6u;
    tree.localY = 3u;
    tree.z = 0;
    tree.graphic = 0x0CCAu;
    tree.tileFlags = kDioramaTileFlag_Foliage;
    tree.height = 20u;
    chunk.statics.push_back(tree);

    // Roof at z=20 (subject to roof cutaway & MaxDrawZ!)
    DioramaStaticInstance roof;
    roof.localX = 2u;
    roof.localY = 2u;
    roof.z = 20;
    roof.graphic = 0x05A0u;
    roof.tileFlags = kDioramaTileFlag_Roof;
    roof.height = 4u;
    chunk.statics.push_back(roof);

    // Upper floor static at z=24 (subject to MaxDrawZ cutaway)
    DioramaStaticInstance upperWall;
    upperWall.localX = 2u;
    upperWall.localY = 3u;
    upperWall.z = 24;
    upperWall.graphic = 0x0026u;
    upperWall.tileFlags = kDioramaTileFlag_Wall;
    upperWall.height = 20u;
    chunk.statics.push_back(upperWall);

    // A) Full exterior view (noDrawRoof = false, maxDrawZ = 127)
    DioramaChunkMeshData fullMesh;
    DioramaWorldMesh_BuildChunk(chunk, &fullMesh);

    EXPECT_TRUE(fullMesh.architecturalMeshCount == 7u);
    EXPECT_TRUE(fullMesh.roofSkippedCount == 0u);
    EXPECT_TRUE(fullMesh.cutawaySkippedCount == 0u);
    EXPECT_TRUE(fullMesh.shadowProxyIndexCount > 0u);
    EXPECT_TRUE(
        fullMesh.shadowProxyIndexOffset + fullMesh.shadowProxyIndexCount == fullMesh.indices.size());

    bool hasRoofVert = false;
    bool hasDoorVert = false;
    bool hasProxyVert = false;
    for (size_t i = 0u; i < fullMesh.vertices.size(); ++i)
    {
        const uint32_t fl = fullMesh.vertices[i].materialFlags;
        if ((fl & kDioramaVertexFlag_Roof) != 0u) hasRoofVert = true;
        if ((fl & kDioramaVertexFlag_Doorway) != 0u) hasDoorVert = true;
        if ((fl & kDioramaVertexFlag_ProxyShadow) != 0u) hasProxyVert = true;
        const float *n = fullMesh.vertices[i].normal;
        const float nLen = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        EXPECT_NEAR(nLen, 1.0f, 1e-3f);
    }
    EXPECT_TRUE(hasRoofVert);
    EXPECT_TRUE(hasDoorVert);
    EXPECT_TRUE(hasProxyVert);

    // Verify RoofSlope emits 4 non-degenerate positive-area triangles covering all 4 sloped faces!
    uint32_t roofTriCount = 0u;
    for (uint32_t idx = 0u; idx + 2u < fullMesh.opaqueIndexCount; idx += 3u)
    {
        const DioramaWorldVertex &v0 = fullMesh.vertices[fullMesh.indices[idx + 0u]];
        const DioramaWorldVertex &v1 = fullMesh.vertices[fullMesh.indices[idx + 1u]];
        const DioramaWorldVertex &v2 = fullMesh.vertices[fullMesh.indices[idx + 2u]];
        if ((v0.materialFlags & kDioramaVertexFlag_Roof) != 0u)
        {
            const float ax = v1.pos[0] - v0.pos[0];
            const float ay = v1.pos[1] - v0.pos[1];
            const float bx = v2.pos[0] - v0.pos[0];
            const float by = v2.pos[1] - v0.pos[1];
            const float area2D = std::fabs(ax * by - ay * bx) * 0.5f;
            EXPECT_TRUE(area2D > 1.0f);
            ++roofTriCount;
        }
    }
    EXPECT_TRUE(roofTriCount == 4u);

    // B) Roof cutaway enabled (noDrawRoof = true, maxDrawZ = 20)
    chunk.noDrawRoof = true;
    chunk.maxDrawZ = 20;
    DioramaChunkMeshData cutawayMesh;
    DioramaWorldMesh_BuildChunk(chunk, &cutawayMesh);

    EXPECT_TRUE(cutawayMesh.roofSkippedCount == 1u);
    EXPECT_TRUE(cutawayMesh.cutawaySkippedCount == 1u);
    EXPECT_TRUE(cutawayMesh.architecturalMeshCount == 5u);
    bool hasRoofVertAfter = false;
    for (size_t i = 0u; i < cutawayMesh.vertices.size(); ++i)
    {
        if ((cutawayMesh.vertices[i].materialFlags & kDioramaVertexFlag_Roof) != 0u)
        {
            hasRoofVertAfter = true;
        }
    }
    EXPECT_TRUE(!hasRoofVertAfter);
}

struct EvictCounter
{
    uint32_t count = 0u;
};

static void OnTestEvict(DioramaCachedChunk &chunk, void *userData)
{
    EvictCounter *c = static_cast<EvictCounter *>(userData);
    if (c != nullptr && chunk.gpuUserHandle != nullptr)
    {
        ++c->count;
    }
}

void TestLruChunkCacheBudgetAndInactiveRelease()
{
    // 1. Hard budget cap <= 256 MB enforced even if caller requests 512 MB.
    DioramaChunkCache maxCache(512ull * 1024ull * 1024ull);
    EXPECT_TRUE(maxCache.GetMaxBudgetBytes() == kDioramaChunkCacheMaxBudgetBytes);
    EXPECT_TRUE(maxCache.GetTotalBytes() == 0ull);

    // 2. Build one typical chunk to measure exact CPU+GPU byte footprint.
    DioramaChunkInput sample = MakeFlatGrassChunk(0u, 0, 0, 0);
    DioramaChunkMeshData sampleMesh;
    DioramaWorldMesh_BuildChunk(sample, &sampleMesh);
    const uint64_t oneChunkTotal = sampleMesh.ComputeCpuBytes() + sampleMesh.ComputeGpuBytes();
    EXPECT_TRUE(oneChunkTotal > 0ull);

    // Set budget to hold at most 3 chunks (CPU + GPU combined).
    DioramaChunkCache lru(oneChunkTotal * 3ull + 64ull);
    EvictCounter evictions;
    lru.SetEvictCallback(&OnTestEvict, &evictions);

    for (int i = 0; i < 3; ++i)
    {
        DioramaChunkInput in = MakeFlatGrassChunk(0u, i, 0, 0);
        DioramaChunkMeshData m;
        DioramaWorldMesh_BuildChunk(in, &m);
        const uint64_t gpuB = m.ComputeGpuBytes();
        DioramaCachedChunk *c = lru.InsertOrUpdate(in, std::move(m), uint64_t(i + 1), 0ull);
        EXPECT_TRUE(c != nullptr);
        lru.SetChunkGpuState(
            in.key, reinterpret_cast<void *>(uintptr_t(i + 1)), gpuB, true);
    }
    EXPECT_TRUE(lru.GetChunkCount() == 3u);
    EXPECT_TRUE(lru.GetTotalBytes() <= lru.GetMaxBudgetBytes());
    EXPECT_TRUE(lru.GetEvictionCount() == 0ull);

    // Touch chunk (0, 0) on frame 10 so chunk (1, 0) becomes the oldest LRU entry.
    EXPECT_TRUE(lru.FindAndTouch({ 0u, 0, 0 }, 10ull) != nullptr);

    // Insert 4th chunk (3, 0) on frame 11 -> chunk (1, 0) MUST be evicted!
    {
        DioramaChunkInput in = MakeFlatGrassChunk(0u, 3, 0, 0);
        DioramaChunkMeshData m;
        DioramaWorldMesh_BuildChunk(in, &m);
        const uint64_t gpuB = m.ComputeGpuBytes();
        lru.InsertOrUpdate(in, std::move(m), 11ull, 0ull);
        lru.SetChunkGpuState(in.key, reinterpret_cast<void *>(uintptr_t(4)), gpuB, true);
    }
    EXPECT_TRUE(lru.GetTotalBytes() <= lru.GetMaxBudgetBytes());
    EXPECT_TRUE(lru.GetEvictionCount() >= 1ull);
    EXPECT_TRUE(evictions.count >= 1u);
    EXPECT_TRUE(lru.FindConst({ 0u, 1, 0 }) == nullptr); // Oldest evicted
    EXPECT_TRUE(lru.FindConst({ 0u, 0, 0 }) != nullptr); // Recently touched survived
    EXPECT_TRUE(lru.FindConst({ 0u, 3, 0 }) != nullptr); // Newly inserted present

    // 3. Cutaway dirty invalidation marks chunks dirty.
    lru.MarkDirtyForCutaway(20, true);
    const DioramaCachedChunk *touched = lru.FindConst({ 0u, 0, 0 });
    EXPECT_TRUE(touched != nullptr && touched->dirty);

    // 4. Switching RendererTier != 2 -> ReleaseAll() guarantees strictly 0 B allocated!
    lru.ReleaseAll();
    EXPECT_TRUE(lru.GetChunkCount() == 0u);
    EXPECT_TRUE(lru.GetTotalCpuBytes() == 0ull);
    EXPECT_TRUE(lru.GetTotalGpuBytes() == 0ull);
    EXPECT_TRUE(lru.GetTotalBytes() == 0ull);
}

void TestRsk12UprightSpriteNonClipping()
{
    // 1. Flat ground vs steep sloped terrain: slope bias increases monotonically, stays < 0.65.
    const DioramaFootPlaneBiasResult flat =
        DioramaWorldMesh_ComputeUprightSpriteFootPlaneBias(100, 100, 0.0f, 0.0f, false, 200.0f);
    const DioramaFootPlaneBiasResult sloped =
        DioramaWorldMesh_ComputeUprightSpriteFootPlaneBias(100, 100, 0.0f, 8.0f, false, 200.0f);
    const DioramaFootPlaneBiasResult slopedNearWall =
        DioramaWorldMesh_ComputeUprightSpriteFootPlaneBias(100, 100, 0.0f, 8.0f, true, 200.0f);

    EXPECT_TRUE(flat.slopeClearanceBias > 0.0f);
    EXPECT_TRUE(sloped.slopeClearanceBias > flat.slopeClearanceBias);
    EXPECT_TRUE(slopedNearWall.wallClearanceBias > 0.0f);
    EXPECT_TRUE(slopedNearWall.finalDepthKey > sloped.finalDepthKey);
    EXPECT_TRUE(slopedNearWall.finalDepthKey - flat.baseDepthKey < 0.65f);
    EXPECT_TRUE(sloped.footPlaneWorldYOffsetPx < 0.0f);
    EXPECT_NEAR(flat.footPlaneWorldYOffsetPx, 0.0f, 1e-6f);

    // 2. Doorways NEVER clip walking mobiles even directly in front!
    EXPECT_TRUE(!DioramaWorldMesh_ShouldClipAgainstDioramaWall(
        100, 100, 0.0f, 101, 100, 0.0f, 20.0f, true));

    // 3. Walls behind or on same diagonal NEVER clip upright sprite silhouette.
    EXPECT_TRUE(!DioramaWorldMesh_ShouldClipAgainstDioramaWall(
        100, 100, 0.0f, 99, 100, 0.0f, 20.0f, false));
    EXPECT_TRUE(!DioramaWorldMesh_ShouldClipAgainstDioramaWall(
        100, 100, 0.0f, 100, 100, 0.0f, 20.0f, false));
    EXPECT_TRUE(!DioramaWorldMesh_ShouldClipAgainstDioramaWall(
        100, 100, 0.0f, 101, 99, 0.0f, 20.0f, false));

    // 4. Foreground solid wall overlapping sprite Z DOES occlude cleanly.
    EXPECT_TRUE(DioramaWorldMesh_ShouldClipAgainstDioramaWall(
        100, 100, 0.0f, 101, 100, 0.0f, 20.0f, false));

    // 5. Foreground wall completely below or above sprite Z does NOT clip.
    EXPECT_TRUE(!DioramaWorldMesh_ShouldClipAgainstDioramaWall(
        100, 100, 20.0f, 101, 100, 0.0f, 18.0f, false));
    EXPECT_TRUE(!DioramaWorldMesh_ShouldClipAgainstDioramaWall(
        100, 100, 0.0f, 101, 100, 20.0f, 40.0f, false));
}

void TestMultiTileTreeShadowsAndNonCanopyClassification()
{
    // 1. Non-canopy tiles must not be misclassified as tall foliage shadow casters.
    const DioramaMaterialParams treeTerrain =
        DioramaMaterialTable_ClassifyStatic(0x2E69u, 0ull, 0u, false, 0u, "tree terrain");
    EXPECT_TRUE(!treeTerrain.isFoliage);
    EXPECT_TRUE(!treeTerrain.castsShadow);
    EXPECT_TRUE(treeTerrain.extrusionTemplate == DioramaExtrusionTemplate::FlatFloorDecal);

    const DioramaMaterialParams fallenLeaves =
        DioramaMaterialTable_ClassifyStatic(0x1B1Fu, 0ull, 0u, false, 0u, "leaves");
    EXPECT_TRUE(!fallenLeaves.isFoliage);
    EXPECT_TRUE(!fallenLeaves.castsShadow);

    const DioramaMaterialParams stump =
        DioramaMaterialTable_ClassifyStatic(0x0DACu, kDioramaTileFlag_Impassable, 6u, false, 0u, "tree stump");
    EXPECT_TRUE(!stump.isFoliage);
    EXPECT_TRUE(stump.materialClass == DioramaMaterialClass::Wood);

    const DioramaMaterialParams sail =
        DioramaMaterialTable_ClassifyStatic(0x3E59u, kDioramaTileFlag_Foliage, 20u, false, 0u, "sail");
    EXPECT_TRUE(!sail.isFoliage);

    const DioramaMaterialParams vines =
        DioramaMaterialTable_ClassifyStatic(0x0D81u, 0ull, 10u, false, 0u, "vines");
    EXPECT_TRUE(!vines.castsShadow);

    const DioramaMaterialParams fern =
        DioramaMaterialTable_ClassifyStatic(0x0C9Fu, 0ull, 0u, false, 0u, "fern");
    EXPECT_TRUE(!fern.castsShadow);

    // 2. Large multi-tile tree (Jhelom-style 5-tile horizontal diagonal span: 1 impassable trunk
    //    tile + 4 overhang tree/leaves strips) must:
    //    - Emit ZERO foliage vertices in opaqueIndices (no opaque G-Buffer card self-shadowing!)
    //    - Deduplicate overlapping tree+leaves on the same tile
    //    - Emit grounded trunk vertices ONLY on the impassable trunk tile (not on outer strips)
    DioramaChunkInput chunk = MakeFlatGrassChunk(0u, 10, 10, 0);
    for (int k = 0; k < 5; ++k)
    {
        const uint8_t lx = uint8_t(1 + k);
        const uint8_t ly = uint8_t(6 - k);
        if (k >= 1 && k <= 3)
        {
            DioramaStaticInstance treeSlice;
            treeSlice.localX = lx;
            treeSlice.localY = ly;
            treeSlice.z = 0;
            treeSlice.graphic = uint16_t(0x0D6Eu + k);
            treeSlice.tileFlags = (k == 2) ? kDioramaTileFlag_Impassable : 0ull;
            treeSlice.height = 20u;
            std::strncpy(treeSlice.nameHint, "tree", sizeof(treeSlice.nameHint) - 1u);
            chunk.statics.push_back(treeSlice);
        }
        DioramaStaticInstance leavesSlice;
        leavesSlice.localX = lx;
        leavesSlice.localY = ly;
        leavesSlice.z = 0;
        leavesSlice.graphic = uint16_t(0x0D7Au + k);
        leavesSlice.tileFlags = kDioramaTileFlag_Foliage;
        leavesSlice.height = 2u;
        std::strncpy(leavesSlice.nameHint, "leaves", sizeof(leavesSlice.nameHint) - 1u);
        chunk.statics.push_back(leavesSlice);
    }

    DioramaChunkMeshData mesh;
    DioramaWorldMesh_BuildChunk(chunk, &mesh);

    // Terrain-only opaque indices (64 quads * 6 indices = 384): zero opaque foliage cards!
    EXPECT_TRUE(mesh.opaqueIndexCount == 64u * 6u);
    EXPECT_TRUE(mesh.shadowProxyIndexCount > 0u);

    // Verify all shadow proxy vertices belong to foliage and that ground-level trunk vertices
    // (worldZ == 0) exist ONLY near the single trunk tile (lx=3, ly=4 -> cx=(83-84)*22 = -22).
    const float trunkCx = float((10 * 8 + 3) - (10 * 8 + 4)) * 22.0f;
    uint32_t groundTrunkVerts = 0u;
    uint32_t strayGroundVerts = 0u;
    for (uint32_t idx = mesh.shadowProxyIndexOffset;
         idx < mesh.shadowProxyIndexOffset + mesh.shadowProxyIndexCount;
         ++idx)
    {
        const DioramaWorldVertex &v = mesh.vertices[mesh.indices[idx]];
        EXPECT_TRUE((v.materialFlags & kDioramaVertexFlag_CastsShadow) != 0u);
        EXPECT_TRUE((v.materialFlags & kDioramaVertexFlag_ProxyShadow) != 0u);
        if (v.worldZ < 1.0f)
        {
            if (std::fabs(v.pos[0] - trunkCx) <= 10.0f)
            {
                ++groundTrunkVerts;
            }
            else
            {
                ++strayGroundVerts;
            }
        }
    }
    EXPECT_TRUE(groundTrunkVerts > 0u);
    EXPECT_TRUE(strayGroundVerts == 0u);
}

} // namespace

int main()
{
    TestMaterialClassification();
    TestOrthoTerrainAndCliffSkirts();
    TestArchitectureTemplatesProxyShadowsAndCutaway();
    TestLruChunkCacheBudgetAndInactiveRelease();
    TestRsk12UprightSpriteNonClipping();
    TestMultiTileTreeShadowsAndNonCanopyClassification();

    if (g_Failures != 0)
    {
        std::fprintf(stderr, "diorama_mesh_test: %d failure(s)\n", g_Failures);
        return 1;
    }
    std::printf("diorama_mesh_test: all tests passed\n");
    return 0;
}
