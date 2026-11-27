// SPDX-License-Identifier: AGPL-3.0-or-later

#include "DioramaWorldMesh.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <utility>

namespace {

static inline float Clamp01(float v)
{
    if (v < 0.0f)
    {
        return 0.0f;
    }
    if (v > 1.0f)
    {
        return 1.0f;
    }
    return v;
}

static inline void Normalize3(float v[3])
{
    const float lenSq = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
    if (lenSq > 1e-10f)
    {
        const float inv = 1.0f / std::sqrt(lenSq);
        v[0] *= inv;
        v[1] *= inv;
        v[2] *= inv;
    }
    else
    {
        v[0] = 0.0f;
        v[1] = 0.0f;
        v[2] = 1.0f;
    }
}

static inline void Cross3(const float a[3], const float b[3], float out[3])
{
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

static inline float TileDepthKey(float tileX, float tileY, float tileZ)
{
    return (tileX + tileY) + (127.0f + tileZ) * 0.01f;
}

static inline uint32_t MaterialFlagsFromParams(
    const DioramaMaterialParams &mat, bool isCliffSkirt, bool isProxyShadow)
{
    uint32_t flags = kDioramaVertexFlag_None;
    if (mat.isRoof)
    {
        flags |= kDioramaVertexFlag_Roof;
    }
    if (mat.isWall)
    {
        flags |= kDioramaVertexFlag_Wall;
    }
    if (mat.isWater)
    {
        flags |= kDioramaVertexFlag_Water;
    }
    if (mat.isFoliage)
    {
        flags |= kDioramaVertexFlag_Foliage;
    }
    if (mat.castsShadow)
    {
        flags |= kDioramaVertexFlag_CastsShadow;
    }
    if (isProxyShadow)
    {
        flags |= kDioramaVertexFlag_ProxyShadow;
    }
    if (isCliffSkirt)
    {
        flags |= kDioramaVertexFlag_CliffSkirt;
    }
    if (mat.isDoorway)
    {
        flags |= kDioramaVertexFlag_Doorway;
    }
    if (mat.isLavaOrFire || mat.emissiveIntensity > 0.01f)
    {
        flags |= kDioramaVertexFlag_Emissive;
    }
    return flags;
}

struct MeshBuilder
{
    DioramaChunkMeshData *mesh;
    bool hasBounds;

    explicit MeshBuilder(DioramaChunkMeshData *out)
        : mesh(out)
        , hasBounds(false)
    {
    }

    void ExpandBounds(const float p[3])
    {
        if (!hasBounds)
        {
            mesh->aabbMin[0] = mesh->aabbMax[0] = p[0];
            mesh->aabbMin[1] = mesh->aabbMax[1] = p[1];
            mesh->aabbMin[2] = mesh->aabbMax[2] = p[2];
            hasBounds = true;
            return;
        }
        for (int i = 0; i < 3; ++i)
        {
            if (p[i] < mesh->aabbMin[i])
            {
                mesh->aabbMin[i] = p[i];
            }
            if (p[i] > mesh->aabbMax[i])
            {
                mesh->aabbMax[i] = p[i];
            }
        }
    }

    uint32_t PushVertex(
        float x,
        float y,
        float depthKey,
        const float normal[3],
        float u,
        float v,
        const float albedoRgb[3],
        float alpha,
        const DioramaMaterialParams &mat,
        float aoScale,
        float worldZ,
        uint32_t flags)
    {
        DioramaWorldVertex vert = {};
        vert.pos[0] = x;
        vert.pos[1] = y;
        vert.pos[2] = depthKey;
        vert.normal[0] = normal[0];
        vert.normal[1] = normal[1];
        vert.normal[2] = normal[2];
        vert.uv[0] = u;
        vert.uv[1] = v;
        vert.albedoRgba =
            DioramaWorldMesh_PackRGBA8(albedoRgb[0], albedoRgb[1], albedoRgb[2], alpha);
        vert.ormRgba = DioramaWorldMesh_PackRGBA8(
            Clamp01(mat.ao * aoScale), mat.roughness, mat.metallic, mat.wetness);
        vert.emissive[0] = mat.emissiveColor[0];
        vert.emissive[1] = mat.emissiveColor[1];
        vert.emissive[2] = mat.emissiveColor[2];
        vert.emissive[3] = float(mat.shadingClass);
        vert.worldZ = worldZ;
        vert.materialFlags = flags;
        ExpandBounds(vert.pos);
        const uint32_t idx = static_cast<uint32_t>(mesh->vertices.size());
        mesh->vertices.push_back(vert);
        return idx;
    }

    void PushTri(uint32_t i0, uint32_t i1, uint32_t i2, std::vector<uint32_t> &targetIndices)
    {
        targetIndices.push_back(i0);
        targetIndices.push_back(i1);
        targetIndices.push_back(i2);
    }

    void PushQuad(
        const float p0[3],
        const float p1[3],
        const float p2[3],
        const float p3[3],
        const float normal[3],
        const float albedoRgb[3],
        const DioramaMaterialParams &mat,
        float topAo,
        float bottomAo,
        float worldZTop,
        float worldZBottom,
        uint32_t flags,
        std::vector<uint32_t> &targetIndices)
    {
        const uint32_t v0 =
            PushVertex(p0[0], p0[1], p0[2], normal, 0.0f, 0.0f, albedoRgb, 1.0f, mat, topAo, worldZTop, flags);
        const uint32_t v1 =
            PushVertex(p1[0], p1[1], p1[2], normal, 1.0f, 0.0f, albedoRgb, 1.0f, mat, topAo, worldZTop, flags);
        const uint32_t v2 =
            PushVertex(p2[0], p2[1], p2[2], normal, 1.0f, 1.0f, albedoRgb, 1.0f, mat, bottomAo, worldZBottom, flags);
        const uint32_t v3 =
            PushVertex(p3[0], p3[1], p3[2], normal, 0.0f, 1.0f, albedoRgb, 1.0f, mat, bottomAo, worldZBottom, flags);
        PushTri(v0, v1, v2, targetIndices);
        PushTri(v0, v2, v3, targetIndices);
    }

    // Emits an isometric axis-aligned extruded prism (box) centered around (cx, cyBottom)
    // in UO isometric pixel coordinates with height heightPx and depthKey.
    void PushIsoBox(
        float cx,
        float cyBottom,
        float halfWidthX,
        float halfDepthY,
        float heightPx,
        float depthKeyBase,
        float worldZBase,
        float worldZTop,
        const float albedoRgb[3],
        const DioramaMaterialParams &mat,
        uint32_t flags,
        std::vector<uint32_t> &targetIndices)
    {
        // Isometric diamond footprint in screen-aligned XY:
        // Top cap sits at cyBottom - heightPx, bottom at cyBottom.
        const float topY = cyBottom - heightPx;
        const float botY = cyBottom;
        const float dTop = depthKeyBase + 0.04f;
        const float dBot = depthKeyBase;

        // 4 diamond corners (N, E, S, W) at top and bottom:
        const float tN[3] = { cx, topY - halfDepthY, dTop - 0.02f };
        const float tE[3] = { cx + halfWidthX, topY, dTop };
        const float tS[3] = { cx, topY + halfDepthY, dTop + 0.02f };
        const float tW[3] = { cx - halfWidthX, topY, dTop };

        const float bE[3] = { cx + halfWidthX, botY, dBot };
        const float bS[3] = { cx, botY + halfDepthY, dBot + 0.02f };
        const float bW[3] = { cx - halfWidthX, botY, dBot };

        // Top cap (+Z up)
        const float nTop[3] = { 0.0f, 0.0f, 1.0f };
        PushQuad(
            tN, tE, tS, tW, nTop, albedoRgb, mat, 1.0f, 0.96f, worldZTop, worldZTop, flags,
            targetIndices);

        // Front-left (SW) face
        const float nSW[3] = { -0.70710678f, 0.70710678f, 0.0f };
        PushQuad(
            tW, tS, bS, bW, nSW, albedoRgb, mat, 0.96f, 0.72f, worldZTop, worldZBase, flags,
            targetIndices);

        // Front-right (SE) face
        const float nSE[3] = { 0.70710678f, 0.70710678f, 0.0f };
        PushQuad(
            tS, tE, bE, bS, nSE, albedoRgb, mat, 0.96f, 0.72f, worldZTop, worldZBase, flags,
            targetIndices);
    }

    // Emits a vertical cliff skirt quad along an edge from upper endpoints down to lower Z.
    void PushCliffSkirt(
        float x0,
        float y0Top,
        float y0Bot,
        float d0,
        float x1,
        float y1Top,
        float y1Bot,
        float d1,
        const float normal[3],
        float zTop,
        float zBot,
        const DioramaMaterialParams &cliffMat,
        std::vector<uint32_t> &targetIndices)
    {
        const float p0[3] = { x0, y0Top, d0 - 0.005f };
        const float p1[3] = { x1, y1Top, d1 - 0.005f };
        const float p2[3] = { x1, y1Bot, d1 - 0.005f };
        const float p3[3] = { x0, y0Bot, d0 - 0.005f };
        const uint32_t flags = MaterialFlagsFromParams(cliffMat, true, false);
        PushQuad(
            p0,
            p1,
            p2,
            p3,
            normal,
            cliffMat.baseColorTint,
            cliffMat,
            0.90f,
            0.55f,
            zTop,
            zBot,
            flags,
            targetIndices);
        ++mesh->cliffSkirtQuadCount;
    }
};

static inline void BlendAlbedoColor(
    const DioramaMaterialParams &mat, bool hasBaseColor, const float baseRgb[3], float outRgb[3])
{
    if (hasBaseColor)
    {
        // Blend radar/art base color with calibrated material tint for natural PBR albedo.
        for (int c = 0; c < 3; ++c)
        {
            outRgb[c] = Clamp01(baseRgb[c] * 0.65f + mat.baseColorTint[c] * 0.35f);
        }
    }
    else
    {
        outRgb[0] = mat.baseColorTint[0];
        outRgb[1] = mat.baseColorTint[1];
        outRgb[2] = mat.baseColorTint[2];
    }
}

static void EmitStaticArchitecture(
    MeshBuilder &builder,
    const DioramaStaticInstance &inst,
    const DioramaMaterialParams &mat,
    int32_t worldTileX,
    int32_t worldTileY,
    std::vector<uint32_t> &opaqueIndices,
    std::vector<uint32_t> &shadowProxyIndices)
{
    const float cx = float(worldTileX - worldTileY) * 22.0f;
    const float cyBottom = float(worldTileX + worldTileY) * 22.0f - float(inst.z) * 4.0f;
    const float depthKey = TileDepthKey(float(worldTileX), float(worldTileY), float(inst.z));
    const float hUnits = (inst.height > 0u) ? float(inst.height) : 4.0f;
    const float heightPx = std::max(4.0f, hUnits * 4.0f);
    const float zBase = float(inst.z);
    const float zTop = zBase + hUnits;

    float albedoRgb[3] = {};
    BlendAlbedoColor(mat, inst.hasBaseColor, inst.baseColorRgb, albedoRgb);

    const uint32_t flags = MaterialFlagsFromParams(mat, false, false);
    const uint32_t proxyFlags = MaterialFlagsFromParams(mat, false, true);

    switch (mat.extrusionTemplate)
    {
        case DioramaExtrusionTemplate::None:
            return;

        case DioramaExtrusionTemplate::FlatFloorDecal:
        {
            const float d = depthKey + 0.02f;
            const float nUp[3] = { 0.0f, 0.0f, 1.0f };
            const float pN[3] = { cx, cyBottom - 22.0f, d - 0.01f };
            const float pE[3] = { cx + 22.0f, cyBottom, d };
            const float pS[3] = { cx, cyBottom + 22.0f, d + 0.01f };
            const float pW[3] = { cx - 22.0f, cyBottom, d };
            builder.PushQuad(
                pN, pE, pS, pW, nUp, albedoRgb, mat, 1.0f, 0.98f, zBase, zBase, flags,
                opaqueIndices);
            ++builder.mesh->architecturalMeshCount;
            break;
        }

        case DioramaExtrusionTemplate::ThinWallNorthWest:
        {
            const float wallH = std::max(heightPx, 64.0f);
            builder.PushIsoBox(
                cx - 6.0f, cyBottom - 6.0f, 16.0f, 6.0f, wallH, depthKey + 0.04f, zBase,
                zBase + wallH * 0.25f, albedoRgb, mat, flags, opaqueIndices);
            ++builder.mesh->architecturalMeshCount;
            break;
        }

        case DioramaExtrusionTemplate::ThinWallNorthEast:
        {
            const float wallH = std::max(heightPx, 64.0f);
            builder.PushIsoBox(
                cx + 6.0f, cyBottom - 6.0f, 16.0f, 6.0f, wallH, depthKey + 0.04f, zBase,
                zBase + wallH * 0.25f, albedoRgb, mat, flags, opaqueIndices);
            ++builder.mesh->architecturalMeshCount;
            break;
        }

        case DioramaExtrusionTemplate::WallCornerPillar:
        case DioramaExtrusionTemplate::MultiHouseBlock:
        {
            const float wallH = std::max(heightPx, 60.0f);
            builder.PushIsoBox(
                cx, cyBottom, 14.0f, 12.0f, wallH, depthKey + 0.04f, zBase,
                zBase + wallH * 0.25f, albedoRgb, mat, flags, opaqueIndices);
            ++builder.mesh->architecturalMeshCount;
            break;
        }

        case DioramaExtrusionTemplate::DoorwayArchFrame:
        {
            // Curated hollow doorway arch: two slender side jambs + top lintel beam
            // leaving the central passage 100% open & unobstructed (ADR-006 §3 #3).
            const float archH = std::max(heightPx, 68.0f);
            const float lintelH = 14.0f;
            const float jambH = std::max(16.0f, archH - lintelH);
            // Left jamb
            builder.PushIsoBox(
                cx - 14.0f, cyBottom + 2.0f, 5.0f, 5.0f, jambH, depthKey + 0.03f, zBase,
                zBase + jambH * 0.25f, albedoRgb, mat, flags, opaqueIndices);
            // Right jamb
            builder.PushIsoBox(
                cx + 14.0f, cyBottom + 2.0f, 5.0f, 5.0f, jambH, depthKey + 0.03f, zBase,
                zBase + jambH * 0.25f, albedoRgb, mat, flags, opaqueIndices);
            // Overhead lintel spanning both jambs
            builder.PushIsoBox(
                cx, cyBottom - jambH + 2.0f, 19.0f, 6.0f, lintelH, depthKey + 0.05f,
                zBase + jambH * 0.25f, zBase + archH * 0.25f, albedoRgb, mat, flags, opaqueIndices);
            ++builder.mesh->architecturalMeshCount;
            break;
        }

        case DioramaExtrusionTemplate::ColumnPillar:
        {
            const float colH = std::max(heightPx, 56.0f);
            builder.PushIsoBox(
                cx, cyBottom, 7.5f, 7.5f, colH, depthKey + 0.03f, zBase, zBase + colH * 0.25f,
                albedoRgb, mat, flags, opaqueIndices);
            ++builder.mesh->architecturalMeshCount;
            break;
        }

        case DioramaExtrusionTemplate::BridgeDeck:
        {
            const float deckH = std::max(6.0f, std::min(heightPx, 20.0f));
            builder.PushIsoBox(
                cx, cyBottom, 21.0f, 21.0f, deckH, depthKey + 0.03f, zBase, zBase + deckH * 0.25f,
                albedoRgb, mat, flags, opaqueIndices);
            ++builder.mesh->architecturalMeshCount;
            break;
        }

        case DioramaExtrusionTemplate::RoofSlope:
        {
            // Watertight 4-face hipped roof connecting raised apex to all four diamond eaves
            // (NE, SE, SW, NW) with strictly positive non-degenerate triangle areas and unit normals.
            const float eaveLift = std::max(8.0f, heightPx * 0.25f);
            const float eaveY = cyBottom - eaveLift;
            const float roofRise = 14.0f; // Strictly < 22.0 so apex never coincides with pEaveN
            const float d = depthKey + 0.06f;

            const float pApex[3]  = { cx, eaveY - roofRise, d };
            const float pEaveN[3] = { cx, eaveY - 22.0f, d - 0.02f };
            const float pEaveE[3] = { cx + 22.0f, eaveY, d };
            const float pEaveS[3] = { cx, eaveY + 22.0f, d + 0.02f };
            const float pEaveW[3] = { cx - 22.0f, eaveY, d };

            float nNE[3] = { 0.45f, -0.45f, 0.77f };
            float nSE[3] = { 0.45f, 0.45f, 0.77f };
            float nSW[3] = { -0.45f, 0.45f, 0.77f };
            float nNW[3] = { -0.45f, -0.45f, 0.77f };
            Normalize3(nNE);
            Normalize3(nSE);
            Normalize3(nSW);
            Normalize3(nNW);

            auto pushSlopeTri = [&](const float a[3], const float b[3], const float c[3],
                                    const float nrm[3]) {
                const uint32_t va = builder.PushVertex(
                    a[0], a[1], a[2], nrm, 0.5f, 0.0f, albedoRgb, 1.0f, mat, 1.0f, zTop, flags);
                const uint32_t vb = builder.PushVertex(
                    b[0], b[1], b[2], nrm, 0.0f, 1.0f, albedoRgb, 1.0f, mat, 0.88f, zBase, flags);
                const uint32_t vc = builder.PushVertex(
                    c[0], c[1], c[2], nrm, 1.0f, 1.0f, albedoRgb, 1.0f, mat, 0.88f, zBase, flags);
                builder.PushTri(va, vb, vc, opaqueIndices);
            };

            pushSlopeTri(pApex, pEaveN, pEaveE, nNE);
            pushSlopeTri(pApex, pEaveE, pEaveS, nSE);
            pushSlopeTri(pApex, pEaveS, pEaveW, nSW);
            pushSlopeTri(pApex, pEaveW, pEaveN, nNW);
            ++builder.mesh->architecturalMeshCount;
            break;
        }

        case DioramaExtrusionTemplate::OrientedPbrCard:
        default:
        {
            // Oriented PBR card facing the orthographic camera + compact proxy shadow volume.
            const float cardHalfW = mat.isFoliage ? 22.0f : 14.0f;
            const float cardH = mat.isFoliage ? std::max(heightPx, 72.0f) : std::max(heightPx, 24.0f);
            const float nCard[3] = { 0.0f, 0.4472136f, 0.8944272f };
            const float dCard = depthKey + 0.03f;
            const float p0[3] = { cx - cardHalfW, cyBottom - cardH, dCard };
            const float p1[3] = { cx + cardHalfW, cyBottom - cardH, dCard };
            const float p2[3] = { cx + cardHalfW, cyBottom, dCard };
            const float p3[3] = { cx - cardHalfW, cyBottom, dCard };
            builder.PushQuad(
                p0, p1, p2, p3, nCard, albedoRgb, mat, 1.0f, 0.80f, zBase + cardH * 0.25f, zBase,
                flags, opaqueIndices);
            ++builder.mesh->architecturalMeshCount;

            if (mat.castsShadow)
            {
                // Proxy shadow caster volume for MOD-041 ShadowMapPass (compact iso prism).
                builder.PushIsoBox(
                    cx,
                    cyBottom,
                    cardHalfW * 0.55f,
                    cardHalfW * 0.45f,
                    cardH * 0.85f,
                    depthKey + 0.02f,
                    zBase,
                    zBase + cardH * 0.22f,
                    albedoRgb,
                    mat,
                    proxyFlags,
                    shadowProxyIndices);
            }
            break;
        }
    }
}

} // namespace

uint32_t DioramaWorldMesh_PackRGBA8(float r, float g, float b, float a)
{
    const uint32_t rb = static_cast<uint32_t>(Clamp01(r) * 255.0f + 0.5f);
    const uint32_t gb = static_cast<uint32_t>(Clamp01(g) * 255.0f + 0.5f);
    const uint32_t bb = static_cast<uint32_t>(Clamp01(b) * 255.0f + 0.5f);
    const uint32_t ab = static_cast<uint32_t>(Clamp01(a) * 255.0f + 0.5f);
    return (rb << 0u) | (gb << 8u) | (bb << 16u) | (ab << 24u);
}

int8_t DioramaWorldMesh_DecodeStretchedEastZ(int32_t rectH)
{
    return static_cast<int8_t>((rectH - 1) / 4);
}

void DioramaWorldMesh_BuildChunk(const DioramaChunkInput &input, DioramaChunkMeshData *outMesh)
{
    if (outMesh == nullptr)
    {
        return;
    }
    outMesh->Clear();

    const int32_t baseTileX = input.key.blockX * kDioramaChunkTiles;
    const int32_t baseTileY = input.key.blockY * kDioramaChunkTiles;

    outMesh->vertices.reserve(512u);
    std::vector<uint32_t> opaqueIndices;
    std::vector<uint32_t> shadowProxyIndices;
    opaqueIndices.reserve(1024u);

    MeshBuilder builder(outMesh);

    const DioramaMaterialParams cliffMat =
        DioramaMaterialTable_ClassifyLand(0x021Fu, 0ull, "stone cliff");

    // -----------------------------------------------------------------------
    // 1. 8x8 Terrain Quads with Smooth Corner Heights & Cliff Skirt Extrusion
    // -----------------------------------------------------------------------
    for (int32_t lx = 0; lx < kDioramaChunkTiles; ++lx)
    {
        for (int32_t ly = 0; ly < kDioramaChunkTiles; ++ly)
        {
            const DioramaLandCell &cell = input.land[lx][ly];
            if (cell.ignored)
            {
                continue;
            }

            const int32_t tx = baseTileX + lx;
            const int32_t ty = baseTileY + ly;

            const DioramaMaterialParams mat = DioramaMaterialTable_ClassifyLand(
                cell.tileId, cell.tileFlags, (cell.nameHint[0] != '\0') ? cell.nameHint : nullptr);

            float albedoRgb[3] = {};
            BlendAlbedoColor(mat, cell.hasBaseColor, cell.baseColorRgb, albedoRgb);

            const float zN = float(cell.z);
            const float zE = float(cell.zX1);
            const float zW = float(cell.zY1);
            const float zS = float(cell.zX1Y1);

            const float centerPxX = float(tx - ty) * 22.0f;
            const float centerPxY = float(tx + ty) * 22.0f;

            // Exact UO stretched-land isometric diamond vertex coordinates:
            //   N = (tx,   ty  ) -> (centerX,      centerY - 22 - zN * 4)
            //   E = (tx+1, ty  ) -> (centerX + 22, centerY      - zE * 4)
            //   S = (tx+1, ty+1) -> (centerX,      centerY + 22 - zS * 4)
            //   W = (tx,   ty+1) -> (centerX - 22, centerY      - zW * 4)
            const float pN[3] = { centerPxX, centerPxY - 22.0f - zN * 4.0f,
                                  TileDepthKey(float(tx), float(ty), zN - 1.0f) };
            const float pE[3] = { centerPxX + 22.0f, centerPxY - zE * 4.0f,
                                  TileDepthKey(float(tx) + 0.5f, float(ty), zE - 1.0f) };
            const float pS[3] = { centerPxX, centerPxY + 22.0f - zS * 4.0f,
                                  TileDepthKey(float(tx) + 0.5f, float(ty) + 0.5f, zS - 1.0f) };
            const float pW[3] = { centerPxX - 22.0f, centerPxY - zW * 4.0f,
                                  TileDepthKey(float(tx), float(ty) + 0.5f, zW - 1.0f) };

            // Smooth world-space surface normals derived from corner height gradients
            // (matches CMapBlock::CreateLandTextureRect tangent vectors).
            float nN[3] = { 0.0f, 0.0f, 1.0f };
            float nE[3] = { 0.0f, 0.0f, 1.0f };
            float nS[3] = { 0.0f, 0.0f, 1.0f };
            float nW[3] = { 0.0f, 0.0f, 1.0f };
            {
                const float eNE[3] = { 22.0f, 22.0f, (zE - zN) * 4.0f };
                const float eNW[3] = { -22.0f, 22.0f, (zW - zN) * 4.0f };
                Cross3(eNW, eNE, nN);
                if (nN[2] < 0.0f)
                {
                    nN[0] = -nN[0];
                    nN[1] = -nN[1];
                    nN[2] = -nN[2];
                }
                Normalize3(nN);

                const float eES[3] = { -22.0f, 22.0f, (zS - zE) * 4.0f };
                const float eEN[3] = { -22.0f, -22.0f, (zN - zE) * 4.0f };
                Cross3(eEN, eES, nE);
                if (nE[2] < 0.0f)
                {
                    nE[0] = -nE[0];
                    nE[1] = -nE[1];
                    nE[2] = -nE[2];
                }
                Normalize3(nE);

                const float eSW[3] = { -22.0f, -22.0f, (zW - zS) * 4.0f };
                const float eSE[3] = { 22.0f, -22.0f, (zE - zS) * 4.0f };
                Cross3(eSE, eSW, nS);
                if (nS[2] < 0.0f)
                {
                    nS[0] = -nS[0];
                    nS[1] = -nS[1];
                    nS[2] = -nS[2];
                }
                Normalize3(nS);

                const float eWN[3] = { 22.0f, -22.0f, (zN - zW) * 4.0f };
                const float eWS[3] = { 22.0f, 22.0f, (zS - zW) * 4.0f };
                Cross3(eWS, eWN, nW);
                if (nW[2] < 0.0f)
                {
                    nW[0] = -nW[0];
                    nW[1] = -nW[1];
                    nW[2] = -nW[2];
                }
                Normalize3(nW);
            }

            const uint32_t landFlags = MaterialFlagsFromParams(mat, false, false);
            const uint32_t vN = builder.PushVertex(
                pN[0], pN[1], pN[2], nN, 0.0f, 0.0f, albedoRgb, 1.0f, mat, 1.0f, zN, landFlags);
            const uint32_t vE = builder.PushVertex(
                pE[0], pE[1], pE[2], nE, 1.0f, 0.0f, albedoRgb, 1.0f, mat, 1.0f, zE, landFlags);
            const uint32_t vS = builder.PushVertex(
                pS[0], pS[1], pS[2], nS, 1.0f, 1.0f, albedoRgb, 1.0f, mat, 1.0f, zS, landFlags);
            const uint32_t vW = builder.PushVertex(
                pW[0], pW[1], pW[2], nW, 0.0f, 1.0f, albedoRgb, 1.0f, mat, 1.0f, zW, landFlags);

            // Split quad along shortest elevation diagonal (matches CLandObject::UpdateZ).
            if (std::fabs(zN - zS) <= std::fabs(zE - zW))
            {
                builder.PushTri(vN, vE, vS, opaqueIndices);
                builder.PushTri(vN, vS, vW, opaqueIndices);
            }
            else
            {
                builder.PushTri(vN, vE, vW, opaqueIndices);
                builder.PushTri(vE, vS, vW, opaqueIndices);
            }
            ++outMesh->terrainQuadCount;

            // Vertical cliff skirt extrusion on steep Z deltas along front-facing SE/SW edges.
            // Each endpoint clamps cleanly to the lower-terrace Z floor (never dropping below minZ),
            // all normals are unit-length, and intra/inter-tile skirts never overlap coplanarly.
            const float maxZ = std::max(std::max(zN, zE), std::max(zW, zS));
            const float minZ = std::min(std::min(zN, zE), std::min(zW, zS));
            bool emittedIntraSW = false;
            bool emittedIntraSE = false;
            if ((maxZ - minZ) >= float(kDioramaCliffSkirtThresholdZ))
            {
                const float floorW = centerPxY - minZ * 4.0f;
                const float floorS = centerPxY + 22.0f - minZ * 4.0f;
                const float floorE = centerPxY - minZ * 4.0f;

                if (zW > minZ + 0.5f || zS > minZ + 0.5f)
                {
                    float nCliffSW[3] = { -0.70710678f, 0.70710678f, 0.15f };
                    Normalize3(nCliffSW);
                    builder.PushCliffSkirt(
                        pW[0], pW[1], floorW, pW[2],
                        pS[0], pS[1], floorS, pS[2],
                        nCliffSW, std::max(zW, zS), minZ, cliffMat, opaqueIndices);
                    emittedIntraSW = true;
                }
                if (zS > minZ + 0.5f || zE > minZ + 0.5f)
                {
                    float nCliffSE[3] = { 0.70710678f, 0.70710678f, 0.15f };
                    Normalize3(nCliffSE);
                    builder.PushCliffSkirt(
                        pS[0], pS[1], floorS, pS[2],
                        pE[0], pE[1], floorE, pE[2],
                        nCliffSE, std::max(zS, zE), minZ, cliffMat, opaqueIndices);
                    emittedIntraSE = true;
                }
            }

            // Also extrude inter-tile cliff skirts when an adjacent chunk-internal neighbor
            // drops steeply below this tile (skipping edges already skirted down to <= neighZ).
            if (lx + 1 < kDioramaChunkTiles && !input.land[lx + 1][ly].ignored)
            {
                const float neighZ = float(input.land[lx + 1][ly].z);
                if ((!emittedIntraSE || neighZ < minZ) &&
                    (std::max(zE, zS) - neighZ) >= float(kDioramaCliffSkirtThresholdZ))
                {
                    const float floorE = centerPxY - neighZ * 4.0f;
                    const float floorS = centerPxY + 22.0f - neighZ * 4.0f;
                    float nCliffE[3] = { 0.70710678f, 0.70710678f, 0.10f };
                    Normalize3(nCliffE);
                    builder.PushCliffSkirt(
                        pE[0], pE[1], std::max(pE[1], floorE), pE[2] - 0.004f,
                        pS[0], pS[1], std::max(pS[1], floorS), pS[2] - 0.004f,
                        nCliffE, std::max(zE, zS), neighZ, cliffMat, opaqueIndices);
                }
            }
            if (ly + 1 < kDioramaChunkTiles && !input.land[lx][ly + 1].ignored)
            {
                const float neighZ = float(input.land[lx][ly + 1].z);
                if ((!emittedIntraSW || neighZ < minZ) &&
                    (std::max(zW, zS) - neighZ) >= float(kDioramaCliffSkirtThresholdZ))
                {
                    const float floorW = centerPxY - neighZ * 4.0f;
                    const float floorS = centerPxY + 22.0f - neighZ * 4.0f;
                    float nCliffW[3] = { -0.70710678f, 0.70710678f, 0.10f };
                    Normalize3(nCliffW);
                    builder.PushCliffSkirt(
                        pW[0], pW[1], std::max(pW[1], floorW), pW[2] - 0.004f,
                        pS[0], pS[1], std::max(pS[1], floorS), pS[2] - 0.004f,
                        nCliffW, std::max(zW, zS), neighZ, cliffMat, opaqueIndices);
                }
            }
        }
    }

    // -----------------------------------------------------------------------
    // 2. Statics & CMultiObject Architectural Extrusions (with Roof Cutaway!)
    // -----------------------------------------------------------------------
    for (size_t i = 0u; i < input.statics.size(); ++i)
    {
        const DioramaStaticInstance &inst = input.statics[i];
        if ((inst.tileFlags & kDioramaTileFlag_Internal) != 0ull)
        {
            continue;
        }
        if (inst.localX >= uint8_t(kDioramaChunkTiles) ||
            inst.localY >= uint8_t(kDioramaChunkTiles))
        {
            continue;
        }

        const DioramaMaterialParams mat = DioramaMaterialTable_ClassifyStatic(
            inst.graphic,
            inst.tileFlags,
            inst.height,
            inst.isMulti,
            inst.hue,
            (inst.nameHint[0] != '\0') ? inst.nameHint : nullptr);

        // Roof cutaway & MaxDrawZ filtering (matches CGameScreen::AddTileToRenderList).
        if (input.noDrawRoof && mat.isRoof)
        {
            ++outMesh->roofSkippedCount;
            continue;
        }
        if (int32_t(inst.z) >= input.maxDrawZ)
        {
            ++outMesh->cutawaySkippedCount;
            continue;
        }

        const int32_t worldTileX = baseTileX + int32_t(inst.localX);
        const int32_t worldTileY = baseTileY + int32_t(inst.localY);
        EmitStaticArchitecture(
            builder, inst, mat, worldTileX, worldTileY, opaqueIndices, shadowProxyIndices);
    }

    // Concatenate opaque indices followed by proxy shadow indices into one index buffer.
    outMesh->opaqueIndexCount = static_cast<uint32_t>(opaqueIndices.size());
    outMesh->shadowProxyIndexOffset = outMesh->opaqueIndexCount;
    outMesh->shadowProxyIndexCount = static_cast<uint32_t>(shadowProxyIndices.size());

    outMesh->indices.reserve(opaqueIndices.size() + shadowProxyIndices.size());
    outMesh->indices.insert(outMesh->indices.end(), opaqueIndices.begin(), opaqueIndices.end());
    outMesh->indices.insert(
        outMesh->indices.end(), shadowProxyIndices.begin(), shadowProxyIndices.end());
}

// ---------------------------------------------------------------------------
// RSK-12 Upright Sprite Non-Clipping & Foot-Plane Depth Clearance Helpers
// ---------------------------------------------------------------------------
DioramaFootPlaneBiasResult DioramaWorldMesh_ComputeUprightSpriteFootPlaneBias(
    int32_t tileX,
    int32_t tileY,
    float worldZ,
    float localTerrainSlopeZ,
    bool adjacentSouthEastWall,
    float worldDepthRef)
{
    DioramaFootPlaneBiasResult res;
    res.baseDepthKey = (float(tileX + tileY) - worldDepthRef) + (127.0f + worldZ) * 0.01f;

    const float absSlope = std::fabs(localTerrainSlopeZ);
    // Conservative forward clearance so upright character feet / weapons never slice into
    // tilted terrain triangles while staying strictly behind the next foreground diagonal (+1.0).
    res.slopeClearanceBias = std::min(0.35f, 0.04f + absSlope * 0.025f);
    res.wallClearanceBias = adjacentSouthEastWall ? 0.18f : 0.0f;

    // Keep total clearance strictly < 0.65 so foreground tiles at (tileX+1, tileY) or
    // (tileX, tileY+1) still properly occlude the sprite when intended.
    const float totalBias = std::min(0.60f, res.slopeClearanceBias + res.wallClearanceBias);
    res.finalDepthKey = res.baseDepthKey + totalBias;

    // Tiny vertical foot lift on steep slopes (<= 2 px) prevents 1-2px heel burial.
    res.footPlaneWorldYOffsetPx = (absSlope > 2.0f) ? -std::min(2.0f, (absSlope - 2.0f) * 0.25f) : 0.0f;
    return res;
}

bool DioramaWorldMesh_ShouldClipAgainstDioramaWall(
    int32_t spriteTileX,
    int32_t spriteTileY,
    float spriteZ,
    int32_t wallTileX,
    int32_t wallTileY,
    float wallBaseZ,
    float wallTopZ,
    bool isDoorway)
{
    // Doorways and arches NEVER clip upright walking mobiles (ADR-006 §3 #3 / RSK-12).
    if (isDoorway)
    {
        return false;
    }

    const int32_t spriteDiag = spriteTileX + spriteTileY;
    const int32_t wallDiag = wallTileX + wallTileY;

    // Only a wall strictly in front of the sprite's isometric diagonal can occlude it;
    // walls behind or on the same diagonal never clip into the sprite silhouette.
    if (wallDiag <= spriteDiag)
    {
        return false;
    }

    // Check vertical overlap between sprite [spriteZ, spriteZ + 16] and wall [wallBaseZ, wallTopZ].
    const float spriteTopZ = spriteZ + 16.0f;
    if (wallTopZ <= spriteZ || wallBaseZ >= spriteTopZ)
    {
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// DioramaChunkCache (Strict <= 256 MB CPU+GPU LRU Cache)
// ---------------------------------------------------------------------------
DioramaChunkCache::DioramaChunkCache(uint64_t maxBudgetBytes)
    : m_maxBudgetBytes(std::min(maxBudgetBytes, kDioramaChunkCacheMaxBudgetBytes))
    , m_totalCpuBytes(0ull)
    , m_totalGpuBytes(0ull)
    , m_evictionCount(0ull)
    , m_evictCb(nullptr)
    , m_evictUserData(nullptr)
{
}

DioramaChunkCache::~DioramaChunkCache()
{
    ReleaseAll();
}

void DioramaChunkCache::SetEvictCallback(DioramaChunkEvictCallback cb, void *userData)
{
    m_evictCb = cb;
    m_evictUserData = userData;
}

void DioramaChunkCache::SetMaxBudgetBytes(uint64_t maxBudgetBytes)
{
    m_maxBudgetBytes = std::min(maxBudgetBytes, kDioramaChunkCacheMaxBudgetBytes);
    EnforceBudget(nullptr);
}

DioramaCachedChunk *DioramaChunkCache::FindAndTouch(const DioramaChunkKey &key, uint64_t frameIndex)
{
    auto it = m_entries.find(key);
    if (it == m_entries.end())
    {
        return nullptr;
    }
    it->second.lastUsedFrame = frameIndex;
    return &it->second;
}

const DioramaCachedChunk *DioramaChunkCache::FindConst(const DioramaChunkKey &key) const
{
    auto it = m_entries.find(key);
    if (it == m_entries.end())
    {
        return nullptr;
    }
    return &it->second;
}

DioramaCachedChunk *DioramaChunkCache::InsertOrUpdate(
    const DioramaChunkInput &input,
    DioramaChunkMeshData &&mesh,
    uint64_t frameIndex,
    uint64_t gpuResidentBytes)
{
    const uint64_t newCpuBytes = mesh.ComputeCpuBytes();

    auto it = m_entries.find(input.key);
    if (it != m_entries.end())
    {
        DioramaCachedChunk &existing = it->second;
        if (m_totalCpuBytes >= existing.cpuBytes)
        {
            m_totalCpuBytes -= existing.cpuBytes;
        }
        else
        {
            m_totalCpuBytes = 0ull;
        }
        if (m_totalGpuBytes >= existing.gpuBytes)
        {
            m_totalGpuBytes -= existing.gpuBytes;
        }
        else
        {
            m_totalGpuBytes = 0ull;
        }

        if (m_evictCb != nullptr && existing.gpuUserHandle != nullptr)
        {
            m_evictCb(existing, m_evictUserData);
            existing.gpuUserHandle = nullptr;
        }

        existing.mesh = std::move(mesh);
        existing.cpuBytes = newCpuBytes;
        existing.gpuBytes = gpuResidentBytes;
        existing.lastUsedFrame = frameIndex;
        existing.builtMaxDrawZ = input.maxDrawZ;
        existing.builtNoDrawRoof = input.noDrawRoof;
        existing.builtContentSignature = input.contentSignature;
        existing.dirty = false;
        existing.gpuUploaded = (gpuResidentBytes > 0ull);
        m_totalCpuBytes += existing.cpuBytes;
        m_totalGpuBytes += existing.gpuBytes;

        EnforceBudget(&input.key);
        auto afterIt = m_entries.find(input.key);
        return (afterIt != m_entries.end()) ? &afterIt->second : nullptr;
    }

    DioramaCachedChunk entry;
    entry.key = input.key;
    entry.mesh = std::move(mesh);
    entry.cpuBytes = newCpuBytes;
    entry.gpuBytes = gpuResidentBytes;
    entry.lastUsedFrame = frameIndex;
    entry.builtMaxDrawZ = input.maxDrawZ;
    entry.builtNoDrawRoof = input.noDrawRoof;
    entry.builtContentSignature = input.contentSignature;
    entry.dirty = false;
    entry.gpuUploaded = (gpuResidentBytes > 0ull);
    entry.gpuUserHandle = nullptr;

    m_totalCpuBytes += entry.cpuBytes;
    m_totalGpuBytes += entry.gpuBytes;

    m_entries.emplace(input.key, std::move(entry));
    EnforceBudget(&input.key);

    auto afterIt = m_entries.find(input.key);
    return (afterIt != m_entries.end()) ? &afterIt->second : nullptr;
}

void DioramaChunkCache::SetChunkGpuState(
    const DioramaChunkKey &key, void *gpuUserHandle, uint64_t gpuBytes, bool uploaded)
{
    auto it = m_entries.find(key);
    if (it == m_entries.end())
    {
        return;
    }
    DioramaCachedChunk &entry = it->second;
    if (m_totalGpuBytes >= entry.gpuBytes)
    {
        m_totalGpuBytes -= entry.gpuBytes;
    }
    else
    {
        m_totalGpuBytes = 0ull;
    }
    entry.gpuUserHandle = gpuUserHandle;
    entry.gpuBytes = gpuBytes;
    entry.gpuUploaded = uploaded;
    m_totalGpuBytes += entry.gpuBytes;
    EnforceBudget(&key);
}

void DioramaChunkCache::MarkDirtyForCutaway(int32_t maxDrawZ, bool noDrawRoof)
{
    for (auto &kv : m_entries)
    {
        DioramaCachedChunk &entry = kv.second;
        if (entry.builtMaxDrawZ != maxDrawZ || entry.builtNoDrawRoof != noDrawRoof)
        {
            entry.dirty = true;
        }
    }
}

void DioramaChunkCache::InvalidateChunk(const DioramaChunkKey &key)
{
    auto it = m_entries.find(key);
    if (it != m_entries.end())
    {
        it->second.dirty = true;
    }
}

void DioramaChunkCache::InvalidateMap(uint8_t mapIndex)
{
    std::vector<DioramaChunkKey> toRemove;
    for (const auto &kv : m_entries)
    {
        if (kv.first.mapIndex == mapIndex)
        {
            toRemove.push_back(kv.first);
        }
    }
    for (size_t i = 0u; i < toRemove.size(); ++i)
    {
        EvictEntry(toRemove[i]);
    }
}

void DioramaChunkCache::InvalidateAll()
{
    for (auto &kv : m_entries)
    {
        kv.second.dirty = true;
    }
}

void DioramaChunkCache::ReleaseAll()
{
    for (auto &kv : m_entries)
    {
        if (m_evictCb != nullptr && kv.second.gpuUserHandle != nullptr)
        {
            m_evictCb(kv.second, m_evictUserData);
            kv.second.gpuUserHandle = nullptr;
        }
        kv.second.mesh.Clear();
    }
    m_entries.clear();
    m_totalCpuBytes = 0ull;
    m_totalGpuBytes = 0ull;
}

void DioramaChunkCache::EvictEntry(const DioramaChunkKey &key)
{
    auto it = m_entries.find(key);
    if (it == m_entries.end())
    {
        return;
    }
    DioramaCachedChunk &entry = it->second;
    if (m_evictCb != nullptr && entry.gpuUserHandle != nullptr)
    {
        m_evictCb(entry, m_evictUserData);
        entry.gpuUserHandle = nullptr;
    }
    if (m_totalCpuBytes >= entry.cpuBytes)
    {
        m_totalCpuBytes -= entry.cpuBytes;
    }
    else
    {
        m_totalCpuBytes = 0ull;
    }
    if (m_totalGpuBytes >= entry.gpuBytes)
    {
        m_totalGpuBytes -= entry.gpuBytes;
    }
    else
    {
        m_totalGpuBytes = 0ull;
    }
    entry.mesh.Clear();
    m_entries.erase(it);
    ++m_evictionCount;
}

void DioramaChunkCache::EnforceBudget(const DioramaChunkKey *protectedKey)
{
    while (GetTotalBytes() > m_maxBudgetBytes && !m_entries.empty())
    {
        bool foundCandidate = false;
        DioramaChunkKey oldestKey;
        uint64_t oldestFrame = std::numeric_limits<uint64_t>::max();

        for (const auto &kv : m_entries)
        {
            if (protectedKey != nullptr && kv.first == *protectedKey && m_entries.size() > 1u)
            {
                continue;
            }
            if (!foundCandidate || kv.second.lastUsedFrame < oldestFrame)
            {
                foundCandidate = true;
                oldestFrame = kv.second.lastUsedFrame;
                oldestKey = kv.first;
            }
        }

        if (!foundCandidate)
        {
            break;
        }
        EvictEntry(oldestKey);
    }
}
