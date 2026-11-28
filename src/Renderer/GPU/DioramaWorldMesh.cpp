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

// Exact camera-independent isometric depth key consistent with to_metric_3d():
//   hPx = ((depthKey - worldDepthRef) * 22 - (y - worldDepthRef * 22) - 27.94) * (1 / 1.055)
//       == 4.0 * worldZ (+ small depthBias offset)
// Ensures shared tile corners match bit-for-bit across adjacent terrain/floor/roof tiles
// with zero sawtooth elevation steps in GTAO or PCSS shadow maps, and ensures higher Z
// geometry (e.g., roofs at z >= 20) always wins depth over lower Z walls at any shared pixel.
static inline float MetricDepthKey(float yPx, float worldZ, float depthBias = 0.0f)
{
    return (yPx + worldZ * 4.0f) * (1.0f / 22.0f) + (127.0f + worldZ) * 0.01f + depthBias;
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
    // in UO isometric pixel coordinates with height heightPx and exact metric-3D depth keys.
    void PushIsoBox(
        float cx,
        float cyBottom,
        float halfWidthX,
        float halfDepthY,
        float heightPx,
        float depthBias,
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

        // 4 diamond corners (N, E, S, W) at top and bottom with exact MetricDepthKey so
        // to_metric_3d() recovers flat horizontal base (4*worldZBase) and top (4*worldZTop)
        // with zero sawtooth tilt across adjacent wall/pillar tiles.
        const float tN[3] = { cx, topY - halfDepthY, MetricDepthKey(topY - halfDepthY, worldZTop, depthBias) };
        const float tE[3] = { cx + halfWidthX, topY, MetricDepthKey(topY, worldZTop, depthBias) };
        const float tS[3] = { cx, topY + halfDepthY, MetricDepthKey(topY + halfDepthY, worldZTop, depthBias) };
        const float tW[3] = { cx - halfWidthX, topY, MetricDepthKey(topY, worldZTop, depthBias) };

        const float bN[3] = { cx, botY - halfDepthY, MetricDepthKey(botY - halfDepthY, worldZBase, depthBias) };
        const float bE[3] = { cx + halfWidthX, botY, MetricDepthKey(botY, worldZBase, depthBias) };
        const float bS[3] = { cx, botY + halfDepthY, MetricDepthKey(botY + halfDepthY, worldZBase, depthBias) };
        const float bW[3] = { cx - halfWidthX, botY, MetricDepthKey(botY, worldZBase, depthBias) };

        // Top cap (+Z up)
        const float nTop[3] = { 0.0f, 0.0f, 1.0f };
        PushQuad(
            tN, tE, tS, tW, nTop, albedoRgb, mat, 1.0f, 0.96f, worldZTop, worldZTop, flags,
            targetIndices);

        // Gently beveled front-left (SW) and front-right (SE) normals: preserve clean 3D
        // diorama relief without stamping harsh 90-degree dark/bright vertical facets onto
        // real textured UO brick/plaster walls.
        float nSW[3] = { -0.42f, 0.42f, 0.80f };
        Normalize3(nSW);
        PushQuad(
            tW, tS, bS, bW, nSW, albedoRgb, mat, 0.96f, 0.86f, worldZTop, worldZBase, flags,
            targetIndices);

        float nSE[3] = { 0.42f, 0.42f, 0.80f };
        Normalize3(nSE);
        PushQuad(
            tS, tE, bE, bS, nSE, albedoRgb, mat, 0.96f, 0.86f, worldZTop, worldZBase, flags,
            targetIndices);

        // Watertight rear-left (NW) and rear-right (NE) faces: strictly behind the front
        // faces in orthographic G-Buffer depth so zero visual impact, while closing every
        // wall/pillar/house block into a solid 3D shadow volume from all 360-degree sun
        // and dual-paraboloid torch directions.
        float nNW[3] = { -0.42f, -0.42f, 0.80f };
        Normalize3(nNW);
        PushQuad(
            tN, tW, bW, bN, nNW, albedoRgb, mat, 0.96f, 0.86f, worldZTop, worldZBase, flags,
            targetIndices);

        float nNE[3] = { 0.42f, -0.42f, 0.80f };
        Normalize3(nNE);
        PushQuad(
            tE, tN, bN, bE, nNE, albedoRgb, mat, 0.96f, 0.86f, worldZTop, worldZBase, flags,
            targetIndices);
    }

    // Emits a flush isometric wall slab running NW-SE along the tile's W->S edge
    // ((cx-22, botY) to (cx, botY+22)), extending thickness `slabT` inward toward NE (+t, -t).
    // Adjacent NW-SE wall tiles at (tx+1, ty) share exact vertex coordinates (f1==f0_next,
    // b1==b0_next) so continuous walls form one razor-flat vertical plane with zero sawtooth
    // self-shadowing, zero vertical zebra stripes, and zero 11px bottom gap.
    void PushWallSlabNWSE(
        float cx,
        float cyBottom,
        float slabT,
        float heightPx,
        float depthBias,
        float worldZBase,
        float worldZTop,
        bool emitCapNW,
        bool emitCapSE,
        const float albedoRgb[3],
        const DioramaMaterialParams &mat,
        uint32_t flags,
        std::vector<uint32_t> &targetIndices)
    {
        const float topY = cyBottom - heightPx;
        const float botY = cyBottom;

        const float tF0[3] = { cx - 22.0f,         topY,                  MetricDepthKey(topY,                  worldZTop,  depthBias) };
        const float tF1[3] = { cx,                 topY + 22.0f,          MetricDepthKey(topY + 22.0f,          worldZTop,  depthBias) };
        const float tB1[3] = { cx + slabT,         topY + 22.0f - slabT,  MetricDepthKey(topY + 22.0f - slabT,  worldZTop,  depthBias) };
        const float tB0[3] = { cx - 22.0f + slabT, topY - slabT,          MetricDepthKey(topY - slabT,          worldZTop,  depthBias) };

        const float bF0[3] = { cx - 22.0f,         botY,                  MetricDepthKey(botY,                  worldZBase, depthBias) };
        const float bF1[3] = { cx,                 botY + 22.0f,          MetricDepthKey(botY + 22.0f,          worldZBase, depthBias) };
        const float bB1[3] = { cx + slabT,         botY + 22.0f - slabT,  MetricDepthKey(botY + 22.0f - slabT,  worldZBase, depthBias) };
        const float bB0[3] = { cx - 22.0f + slabT, botY - slabT,          MetricDepthKey(botY - slabT,          worldZBase, depthBias) };

        const float nTop[3] = { 0.0f, 0.0f, 1.0f };
        PushQuad(tB0, tB1, tF1, tF0, nTop, albedoRgb, mat, 1.0f, 0.98f, worldZTop, worldZTop, flags, targetIndices);

        // Outer SW vertical facade (visible front face)
        float nSW[3] = { -0.44f, 0.44f, 0.78f };
        Normalize3(nSW);
        PushQuad(tF0, tF1, bF1, bF0, nSW, albedoRgb, mat, 0.98f, 0.92f, worldZTop, worldZBase, flags, targetIndices);

        // Inner NE back face (watertight for 360-degree sun/torch shadows; behind front face in G-Buffer)
        float nNE[3] = { 0.44f, -0.44f, 0.78f };
        Normalize3(nNE);
        PushQuad(tB1, tB0, bB0, bB1, nNE, albedoRgb, mat, 0.98f, 0.92f, worldZTop, worldZBase, flags, targetIndices);

        // Emit end caps only on free ends to avoid internal seam faces inside straight facades.
        if (emitCapNW)
        {
            float nNW[3] = { -0.44f, -0.44f, 0.78f };
            Normalize3(nNW);
            PushQuad(tB0, tF0, bF0, bB0, nNW, albedoRgb, mat, 0.98f, 0.92f, worldZTop, worldZBase, flags, targetIndices);
        }
        if (emitCapSE)
        {
            float nSE[3] = { 0.44f, 0.44f, 0.78f };
            Normalize3(nSE);
            PushQuad(tF1, tB1, bB1, bF1, nSE, albedoRgb, mat, 0.98f, 0.92f, worldZTop, worldZBase, flags, targetIndices);
        }
    }

    // Emits a flush isometric wall slab running NE-SW along the tile's S->E edge
    // ((cx, botY+22) to (cx+22, botY)), extending thickness `slabT` inward toward NW (-t, -t).
    // Adjacent NE-SW wall tiles at (tx, ty+1) share exact vertex coordinates (f0==f1_next,
    // b0==b1_next) eliminating castle/brick wall sawtooth self-shadowing completely.
    void PushWallSlabNESW(
        float cx,
        float cyBottom,
        float slabT,
        float heightPx,
        float depthBias,
        float worldZBase,
        float worldZTop,
        bool emitCapSW,
        bool emitCapNE,
        const float albedoRgb[3],
        const DioramaMaterialParams &mat,
        uint32_t flags,
        std::vector<uint32_t> &targetIndices)
    {
        const float topY = cyBottom - heightPx;
        const float botY = cyBottom;

        const float tF0[3] = { cx,                 topY + 22.0f,          MetricDepthKey(topY + 22.0f,          worldZTop,  depthBias) };
        const float tF1[3] = { cx + 22.0f,         topY,                  MetricDepthKey(topY,                  worldZTop,  depthBias) };
        const float tB1[3] = { cx + 22.0f - slabT, topY - slabT,          MetricDepthKey(topY - slabT,          worldZTop,  depthBias) };
        const float tB0[3] = { cx - slabT,         topY + 22.0f - slabT,  MetricDepthKey(topY + 22.0f - slabT,  worldZTop,  depthBias) };

        const float bF0[3] = { cx,                 botY + 22.0f,          MetricDepthKey(botY + 22.0f,          worldZBase, depthBias) };
        const float bF1[3] = { cx + 22.0f,         botY,                  MetricDepthKey(botY,                  worldZBase, depthBias) };
        const float bB1[3] = { cx + 22.0f - slabT, botY - slabT,          MetricDepthKey(botY - slabT,          worldZBase, depthBias) };
        const float bB0[3] = { cx - slabT,         botY + 22.0f - slabT,  MetricDepthKey(botY + 22.0f - slabT,  worldZBase, depthBias) };

        const float nTop[3] = { 0.0f, 0.0f, 1.0f };
        PushQuad(tB0, tF0, tF1, tB1, nTop, albedoRgb, mat, 1.0f, 0.98f, worldZTop, worldZTop, flags, targetIndices);

        // Outer SE vertical facade (visible front face)
        float nSE[3] = { 0.44f, 0.44f, 0.78f };
        Normalize3(nSE);
        PushQuad(tF0, tF1, bF1, bF0, nSE, albedoRgb, mat, 0.98f, 0.92f, worldZTop, worldZBase, flags, targetIndices);

        // Inner NW back face (watertight shadow volume)
        float nNW[3] = { -0.44f, -0.44f, 0.78f };
        Normalize3(nNW);
        PushQuad(tB1, tB0, bB0, bB1, nNW, albedoRgb, mat, 0.98f, 0.92f, worldZTop, worldZBase, flags, targetIndices);

        if (emitCapSW)
        {
            float nSW[3] = { -0.44f, 0.44f, 0.78f };
            Normalize3(nSW);
            PushQuad(tB0, tF0, bF0, bB0, nSW, albedoRgb, mat, 0.98f, 0.92f, worldZTop, worldZBase, flags, targetIndices);
        }
        if (emitCapNE)
        {
            float nNE[3] = { 0.44f, -0.44f, 0.78f };
            Normalize3(nNE);
            PushQuad(tF1, tB1, bB1, bF1, nNE, albedoRgb, mat, 0.98f, 0.92f, worldZTop, worldZBase, flags, targetIndices);
        }
    }

    // Emits a slender corner post aligned flush with the tile's South vertex S=(cx, cyBottom+22)
    // so building corner posts never jut past adjacent wall planes or cast seams onto bystanders.
    void PushCornerPostAtSouth(
        float cx,
        float cyBottom,
        float postHalfT,
        float heightPx,
        float depthBias,
        float worldZBase,
        float worldZTop,
        const float albedoRgb[3],
        const DioramaMaterialParams &mat,
        uint32_t flags,
        std::vector<uint32_t> &targetIndices)
    {
        PushIsoBox(
            cx,
            cyBottom + 22.0f - postHalfT,
            postHalfT,
            postHalfT,
            heightPx,
            depthBias,
            worldZBase,
            worldZTop,
            albedoRgb,
            mat,
            flags,
            targetIndices);
    }

    // Emits a smooth 3D rounded tree/shrub shadow proxy (optional slender grounded trunk +
    // 12-sided rounded oblate canopy dome in metric-3D space, with zero sharp cone apex)
    // for MOD-041 PCSS sun shadows.
    void PushRoundedTreeShadowProxy(
        float cx,
        float cyBottom,
        float crownRadiusX,
        float crownRadiusY,
        float totalHeightPx,
        float worldZBase,
        bool emitTrunk,
        bool isLowShrub,
        const float albedoRgb[3],
        const DioramaMaterialParams &mat,
        uint32_t proxyFlags,
        std::vector<uint32_t> &targetIndices)
    {
        // 1. Slender grounded trunk prism ONLY for actual trunk tiles (never overhanging leaves)
        if (emitTrunk && !isLowShrub)
        {
            const float trunkH = totalHeightPx * 0.44f;
            PushIsoBox(
                cx,
                cyBottom,
                4.0f,
                4.0f,
                trunkH,
                0.01f,
                worldZBase,
                worldZBase + trunkH * 0.25f,
                albedoRgb,
                mat,
                proxyFlags,
                targetIndices);
        }

        // 2. 12-sided rounded oblate canopy dome (lower/mid/upper rings + gently domed crown cap)
        //    so elevated foliage casts an organic rounded PCSS shadow without diamond/cone spikes.
        const float hBot = totalHeightPx * (isLowShrub ? 0.10f : 0.38f);
        const float hMid = totalHeightPx * (isLowShrub ? 0.54f : 0.66f);
        const float hUpp = totalHeightPx * (isLowShrub ? 0.84f : 0.88f);
        const float hTop = totalHeightPx * (isLowShrub ? 0.98f : 0.96f);
        const float zBot = worldZBase + hBot * 0.25f;
        const float zMid = worldZBase + hMid * 0.25f;
        const float zUpp = worldZBase + hUpp * 0.25f;
        const float zTop = worldZBase + hTop * 0.25f;

        const float rBotX = crownRadiusX * 0.62f;
        const float rBotY = crownRadiusY * 0.62f;
        const float rUppX = crownRadiusX * 0.68f;
        const float rUppY = crownRadiusY * 0.68f;

        constexpr int kSides = 12;
        constexpr float kTwoPi = 6.28318530718f;
        uint32_t botRing[kSides] = {};
        uint32_t midRing[kSides] = {};
        uint32_t uppRing[kSides] = {};
        for (int s = 0; s < kSides; ++s)
        {
            const float ang = (float(s) / float(kSides)) * kTwoPi;
            const float ca = std::cos(ang);
            const float sa = std::sin(ang);

            float nSide[3] = { ca * 0.36f, sa * 0.36f, 0.89f };
            Normalize3(nSide);

            const float bx = cx + ca * rBotX;
            const float by = (cyBottom - hBot) + sa * rBotY;
            botRing[s] = PushVertex(
                bx, by, MetricDepthKey(by, zBot, 0.01f), nSide, 0.5f, 1.0f, albedoRgb, 1.0f,
                mat, 0.92f, zBot, proxyFlags);

            const float mx = cx + ca * crownRadiusX;
            const float my = (cyBottom - hMid) + sa * crownRadiusY;
            midRing[s] = PushVertex(
                mx, my, MetricDepthKey(my, zMid, 0.01f), nSide, 0.5f, 0.5f, albedoRgb, 1.0f,
                mat, 1.0f, zMid, proxyFlags);

            const float ux = cx + ca * rUppX;
            const float uy = (cyBottom - hUpp) + sa * rUppY;
            uppRing[s] = PushVertex(
                ux, uy, MetricDepthKey(uy, zUpp, 0.01f), nSide, 0.5f, 0.2f, albedoRgb, 1.0f,
                mat, 1.0f, zUpp, proxyFlags);
        }

        const float nUp[3] = { 0.0f, 0.0f, 1.0f };
        const float topCenterY = cyBottom - hTop;
        const uint32_t vTopCenter = PushVertex(
            cx, topCenterY, MetricDepthKey(topCenterY, zTop, 0.01f), nUp, 0.5f, 0.0f, albedoRgb,
            1.0f, mat, 1.0f, zTop, proxyFlags);
        const float botCenterY = cyBottom - hBot;
        const uint32_t vBotCenter = PushVertex(
            cx, botCenterY, MetricDepthKey(botCenterY, zBot, 0.01f), nUp, 0.5f, 1.0f, albedoRgb,
            1.0f, mat, 0.90f, zBot, proxyFlags);

        for (int s = 0; s < kSides; ++s)
        {
            const int sNext = (s + 1) % kSides;
            // Lower rounded belly (botRing -> midRing)
            PushTri(botRing[s], midRing[s], midRing[sNext], targetIndices);
            PushTri(botRing[s], midRing[sNext], botRing[sNext], targetIndices);
            // Upper rounded shoulder (midRing -> uppRing)
            PushTri(midRing[s], uppRing[s], uppRing[sNext], targetIndices);
            PushTri(midRing[s], uppRing[sNext], midRing[sNext], targetIndices);
            // Softly domed top crown cap (uppRing -> topCenter)
            PushTri(uppRing[s], vTopCenter, uppRing[sNext], targetIndices);
            // Bottom canopy cap (closes underside for grazing/overhead sun angles)
            PushTri(vBotCenter, botRing[sNext], botRing[s], targetIndices);
        }
    }

    // Bridges two horizontally adjacent canopy domes along a multi-tile tree's screen-X span
    // so the cast PCSS shadow forms one continuous organic crown with zero sawtooth notches.
    void PushCanopySpanBridge(
        float cxA,
        float cyBotA,
        float zBaseA,
        float cxB,
        float cyBotB,
        float zBaseB,
        float radiusY,
        float totalHeightPx,
        const float albedoRgb[3],
        const DioramaMaterialParams &mat,
        uint32_t proxyFlags,
        std::vector<uint32_t> &targetIndices)
    {
        const float hBot = totalHeightPx * 0.40f;
        const float hMid = totalHeightPx * 0.66f;
        const float hTop = totalHeightPx * 0.92f;
        const float zBotA = zBaseA + hBot * 0.25f;
        const float zMidA = zBaseA + hMid * 0.25f;
        const float zTopA = zBaseA + hTop * 0.25f;
        const float zBotB = zBaseB + hBot * 0.25f;
        const float zMidB = zBaseB + hMid * 0.25f;
        const float zTopB = zBaseB + hTop * 0.25f;
        const float rY = radiusY * 0.90f;
        const float nUp[3] = { 0.0f, 0.0f, 1.0f };

        // 4-point diamond cross-section (top, front, bottom, back) extruded from A to B
        auto emitCross = [&](float cx, float cyBot, float zBot, float zMid, float zTop, uint32_t out[4]) {
            const float yTop = cyBot - hTop;
            const float yFnt = (cyBot - hMid) + rY;
            const float yBot = cyBot - hBot;
            const float yBck = (cyBot - hMid) - rY;
            out[0] = PushVertex(cx, yTop, MetricDepthKey(yTop, zTop, 0.01f), nUp, 0.5f, 0.0f, albedoRgb, 1.0f, mat, 1.0f, zTop, proxyFlags);
            out[1] = PushVertex(cx, yFnt, MetricDepthKey(yFnt, zMid, 0.01f), nUp, 0.5f, 0.5f, albedoRgb, 1.0f, mat, 1.0f, zMid, proxyFlags);
            out[2] = PushVertex(cx, yBot, MetricDepthKey(yBot, zBot, 0.01f), nUp, 0.5f, 1.0f, albedoRgb, 1.0f, mat, 0.92f, zBot, proxyFlags);
            out[3] = PushVertex(cx, yBck, MetricDepthKey(yBck, zMid, 0.01f), nUp, 0.5f, 0.5f, albedoRgb, 1.0f, mat, 1.0f, zMid, proxyFlags);
        };

        uint32_t ringA[4] = {};
        uint32_t ringB[4] = {};
        emitCross(cxA, cyBotA, zBotA, zMidA, zTopA, ringA);
        emitCross(cxB, cyBotB, zBotB, zMidB, zTopB, ringB);

        for (int k = 0; k < 4; ++k)
        {
            const int kn = (k + 1) & 3;
            PushTri(ringA[k], ringB[k], ringB[kn], targetIndices);
            PushTri(ringA[k], ringB[kn], ringA[kn], targetIndices);
        }
    }

    // Emits a vertical cliff skirt quad along an edge from upper endpoints down to lower Z.
    void PushCliffSkirt(
        float x0,
        float y0Top,
        float y0Bot,
        float x1,
        float y1Top,
        float y1Bot,
        float depthBias,
        const float normal[3],
        float z0Top,
        float z1Top,
        float zBot,
        const DioramaMaterialParams &cliffMat,
        std::vector<uint32_t> &targetIndices)
    {
        const float p0[3] = { x0, y0Top, MetricDepthKey(y0Top, z0Top, depthBias) };
        const float p1[3] = { x1, y1Top, MetricDepthKey(y1Top, z1Top, depthBias) };
        const float p2[3] = { x1, y1Bot, MetricDepthKey(y1Bot, zBot, depthBias) };
        const float p3[3] = { x0, y0Bot, MetricDepthKey(y0Bot, zBot, depthBias) };
        const float zTopAvg = std::max(z0Top, z1Top);
        const uint32_t flags = MaterialFlagsFromParams(cliffMat, true, false);
        // Gentle vertex AO keeps cliff embankments sculpted and readable (never crushed black).
        PushQuad(
            p0,
            p1,
            p2,
            p3,
            normal,
            cliffMat.baseColorTint,
            cliffMat,
            0.98f,
            0.86f,
            zTopAvg,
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

enum class WallOrientation : uint8_t
{
    NWSE = 0, // Runs along tx (W->S edge, outer face SW)
    NESW = 1, // Runs along ty (S->E edge, outer face SE)
    Corner = 2,
    Post = 3,
};

static inline bool IsWallPostGraphic(uint16_t g)
{
    switch (g)
    {
        case 0x0009u:
        case 0x0017u:
        case 0x001Du:
        case 0x0027u:
        case 0x0036u:
        case 0x0040u:
        case 0x0044u:
        case 0x005Au:
        case 0x0062u:
        case 0x0066u:
        case 0x006Cu:
        case 0x00CCu:
            return true;
        default:
            return false;
    }
}

static inline bool IsWallCornerGraphic(uint16_t g)
{
    switch (g)
    {
        case 0x0006u:
        case 0x0010u:
        case 0x0014u:
        case 0x001Au:
        case 0x0024u:
        case 0x0033u:
        case 0x003Du:
        case 0x0041u:
        case 0x0052u:
        case 0x0059u:
        case 0x0065u:
        case 0x006Bu:
        case 0x006Du:
        case 0x00C7u:
            return true;
        default:
            return false;
    }
}

static inline bool IsThickCastleWallGraphic(uint16_t g)
{
    return (g >= 0x001Au && g <= 0x0027u) || (g >= 0x0057u && g <= 0x0079u) ||
           (g >= 0x00C6u && g <= 0x00CDu);
}

static inline WallOrientation InferWallOrientationFromGraphic(
    uint16_t g, DioramaExtrusionTemplate tmpl)
{
    if (IsWallPostGraphic(g))
    {
        return WallOrientation::Post;
    }
    if (IsWallCornerGraphic(g))
    {
        return WallOrientation::Corner;
    }
    switch (g)
    {
        // Verified NW-SE (left-half W->S) UO wall graphics
        case 0x0007u: case 0x000Au: case 0x000Cu: case 0x000Eu:
        case 0x0012u: case 0x0016u: case 0x0018u: case 0x001Cu:
        case 0x0025u: case 0x0031u: case 0x0034u: case 0x0037u:
        case 0x0039u: case 0x003Bu: case 0x003Eu: case 0x0042u:
        case 0x0048u: case 0x004Du: case 0x0050u: case 0x0053u:
        case 0x0055u: case 0x0058u: case 0x005Eu: case 0x005Fu:
        case 0x0063u: case 0x0068u: case 0x0069u: case 0x006Fu:
        case 0x0070u: case 0x0078u: case 0x00C8u:
            return WallOrientation::NWSE;

        // Verified NE-SW (right-half S->E) UO wall graphics
        case 0x0008u: case 0x000Bu: case 0x000Du: case 0x000Fu:
        case 0x0011u: case 0x0015u: case 0x0019u: case 0x001Bu:
        case 0x001Fu: case 0x0020u: case 0x0026u: case 0x0035u:
        case 0x0038u: case 0x003Au: case 0x003Cu: case 0x003Fu:
        case 0x0043u: case 0x0046u: case 0x0049u: case 0x004Bu:
        case 0x004Cu: case 0x0054u: case 0x0056u: case 0x0057u:
        case 0x005Du: case 0x0064u: case 0x006Au: case 0x006Eu:
        case 0x0071u: case 0x0079u:
            return WallOrientation::NESW;

        default:
            break;
    }
    if (tmpl == DioramaExtrusionTemplate::ThinWallNorthEast)
    {
        return WallOrientation::NESW;
    }
    if (tmpl == DioramaExtrusionTemplate::WallCornerPillar ||
        tmpl == DioramaExtrusionTemplate::MultiHouseBlock)
    {
        return WallOrientation::Corner;
    }
    return WallOrientation::NWSE;
}

static inline float ComputeRoofSurfaceZ(int8_t instZ, float heightPx)
{
    // Measured UO roof shingle sprites (0x0595..0x05D0) leave the bottom ~20px of their
    // canvas transparent so the actual shingled diamond rests ~20..23px above cyBottom
    // (zSurf = instZ + 5.0..5.75). Matching this exact elevation eliminates roof-eave
    // double-edge ghosting onto adjacent walls, grass, and cobblestones.
    const float liftPx = 20.0f + Clamp01((heightPx - 12.0f) * (1.0f / 16.0f)) * 3.0f;
    return float(instZ) + liftPx * 0.25f;
}

struct ChunkArchContext
{
    struct WallCell
    {
        static constexpr int kMaxLevels = 4;
        int8_t z[kMaxLevels];
        uint8_t count;
    };

    struct RoofCell
    {
        bool hasRoof;
        float surfZ;
    };

    struct FoliageCell
    {
        bool hasFoliage;
        bool hasTrunk;
        bool hasTallTree;
        bool hasLeavesFlag;
        bool emitted;
        int8_t baseZ;
        uint8_t maxHeightUnits;
        float albedoRgb[3];
        DioramaMaterialParams mat;
    };

    WallCell walls[kDioramaChunkTiles][kDioramaChunkTiles];
    RoofCell roofs[kDioramaChunkTiles][kDioramaChunkTiles];
    FoliageCell foliage[kDioramaChunkTiles][kDioramaChunkTiles];

    void Clear()
    {
        for (int lx = 0; lx < kDioramaChunkTiles; ++lx)
        {
            for (int ly = 0; ly < kDioramaChunkTiles; ++ly)
            {
                walls[lx][ly].count = 0u;
                roofs[lx][ly].hasRoof = false;
                roofs[lx][ly].surfZ = 0.0f;
                foliage[lx][ly].hasFoliage = false;
                foliage[lx][ly].hasTrunk = false;
                foliage[lx][ly].hasTallTree = false;
                foliage[lx][ly].hasLeavesFlag = false;
                foliage[lx][ly].emitted = false;
                foliage[lx][ly].baseZ = 0;
                foliage[lx][ly].maxHeightUnits = 0u;
                foliage[lx][ly].albedoRgb[0] = 0.24f;
                foliage[lx][ly].albedoRgb[1] = 0.44f;
                foliage[lx][ly].albedoRgb[2] = 0.18f;
            }
        }
    }

    void AddFoliage(
        int32_t lx,
        int32_t ly,
        const DioramaStaticInstance &inst,
        const DioramaMaterialParams &mat)
    {
        if (lx < 0 || lx >= kDioramaChunkTiles || ly < 0 || ly >= kDioramaChunkTiles)
        {
            return;
        }
        FoliageCell &fc = foliage[lx][ly];
        const bool isImpassable = ((inst.tileFlags & kDioramaTileFlag_Impassable) != 0ull);
        const bool isLeavesFlag = ((inst.tileFlags & kDioramaTileFlag_Foliage) != 0ull);
        if (!fc.hasFoliage)
        {
            fc.hasFoliage = true;
            fc.baseZ = inst.z;
            fc.maxHeightUnits = inst.height;
            fc.mat = mat;
            BlendAlbedoColor(mat, inst.hasBaseColor, inst.baseColorRgb, fc.albedoRgb);
        }
        else
        {
            if (inst.z < fc.baseZ)
            {
                fc.baseZ = inst.z;
            }
            if (inst.height > fc.maxHeightUnits)
            {
                fc.maxHeightUnits = inst.height;
            }
        }
        if (isImpassable && inst.height >= 4u)
        {
            fc.hasTrunk = true;
        }
        if (inst.height >= 10u)
        {
            fc.hasTallTree = true;
        }
        if (isLeavesFlag)
        {
            fc.hasLeavesFlag = true;
        }
    }

    bool HasFoliageNear(int32_t lx, int32_t ly, int8_t refZ) const
    {
        if (lx < 0 || lx >= kDioramaChunkTiles || ly < 0 || ly >= kDioramaChunkTiles)
        {
            return false;
        }
        const FoliageCell &fc = foliage[lx][ly];
        return fc.hasFoliage && (std::abs(int(fc.baseZ) - int(refZ)) <= 6);
    }

    void AddWall(int32_t lx, int32_t ly, int8_t z)
    {
        if (lx < 0 || lx >= kDioramaChunkTiles || ly < 0 || ly >= kDioramaChunkTiles)
        {
            return;
        }
        WallCell &c = walls[lx][ly];
        for (uint8_t i = 0u; i < c.count; ++i)
        {
            if (std::abs(int(c.z[i]) - int(z)) <= 2)
            {
                return;
            }
        }
        if (c.count < WallCell::kMaxLevels)
        {
            c.z[c.count++] = z;
        }
    }

    bool HasWallNear(int32_t lx, int32_t ly, int8_t z) const
    {
        if (lx < 0 || lx >= kDioramaChunkTiles || ly < 0 || ly >= kDioramaChunkTiles)
        {
            return false;
        }
        const WallCell &c = walls[lx][ly];
        for (uint8_t i = 0u; i < c.count; ++i)
        {
            if (std::abs(int(c.z[i]) - int(z)) <= 8)
            {
                return true;
            }
        }
        return false;
    }

    void AddRoof(int32_t lx, int32_t ly, float surfZ)
    {
        if (lx < 0 || lx >= kDioramaChunkTiles || ly < 0 || ly >= kDioramaChunkTiles)
        {
            return;
        }
        RoofCell &r = roofs[lx][ly];
        if (!r.hasRoof || surfZ > r.surfZ)
        {
            r.hasRoof = true;
            r.surfZ = surfZ;
        }
    }

    bool GetRoofNear(int32_t lx, int32_t ly, float refZ, float *outZ) const
    {
        if (lx < 0 || lx >= kDioramaChunkTiles || ly < 0 || ly >= kDioramaChunkTiles)
        {
            return false;
        }
        const RoofCell &r = roofs[lx][ly];
        if (!r.hasRoof || std::fabs(r.surfZ - refZ) > 6.5f)
        {
            return false;
        }
        if (outZ != nullptr)
        {
            *outZ = r.surfZ;
        }
        return true;
    }
};

static void EmitStaticArchitecture(
    MeshBuilder &builder,
    const ChunkArchContext &ctx,
    const DioramaStaticInstance &inst,
    const DioramaMaterialParams &mat,
    int32_t lx,
    int32_t ly,
    int32_t worldTileX,
    int32_t worldTileY,
    std::vector<uint32_t> &opaqueIndices,
    std::vector<uint32_t> &shadowProxyIndices)
{
    const float cx = float(worldTileX - worldTileY) * 22.0f;
    const float cyBottom = float(worldTileX + worldTileY) * 22.0f - float(inst.z) * 4.0f;
    const float hUnits = (inst.height > 0u) ? float(inst.height) : 4.0f;
    const float heightPx = std::max(4.0f, hUnits * 4.0f);
    const float zBase = float(inst.z);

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
            const float nUp[3] = { 0.0f, 0.0f, 1.0f };
            const float pN[3] = { cx, cyBottom - 22.0f, MetricDepthKey(cyBottom - 22.0f, zBase, 0.005f) };
            const float pE[3] = { cx + 22.0f, cyBottom, MetricDepthKey(cyBottom, zBase, 0.005f) };
            const float pS[3] = { cx, cyBottom + 22.0f, MetricDepthKey(cyBottom + 22.0f, zBase, 0.005f) };
            const float pW[3] = { cx - 22.0f, cyBottom, MetricDepthKey(cyBottom, zBase, 0.005f) };
            builder.PushQuad(
                pN, pE, pS, pW, nUp, albedoRgb, mat, 1.0f, 0.98f, zBase, zBase, flags,
                opaqueIndices);
            ++builder.mesh->architecturalMeshCount;
            break;
        }

        case DioramaExtrusionTemplate::ThinWallNorthWest:
        case DioramaExtrusionTemplate::ThinWallNorthEast:
        case DioramaExtrusionTemplate::WallCornerPillar:
        case DioramaExtrusionTemplate::MultiHouseBlock:
        {
            const float wallH = (inst.height > 0u) ? std::max(heightPx, 8.0f) : 64.0f;
            const float zTop = zBase + wallH * 0.25f;
            const float slabT = IsThickCastleWallGraphic(inst.graphic) ? 8.0f : 5.5f;

            // Check explicit corner posts first so corner posts (e.g. 0x0036, 0x005a) never
            // extrude a full 22px slab past the corner of a building onto bystanders.
            if (IsWallPostGraphic(inst.graphic))
            {
                builder.PushCornerPostAtSouth(
                    cx, cyBottom, slabT * 0.85f, wallH, 0.01f, zBase, zTop,
                    albedoRgb, mat, flags, opaqueIndices);
                ++builder.mesh->architecturalMeshCount;
                break;
            }

            const bool hasNW = ctx.HasWallNear(lx - 1, ly, inst.z);
            const bool hasSE = ctx.HasWallNear(lx + 1, ly, inst.z);
            const bool hasNE = ctx.HasWallNear(lx, ly - 1, inst.z);
            const bool hasSW = ctx.HasWallNear(lx, ly + 1, inst.z);
            const bool connNWSE = hasNW || hasSE;
            const bool connNESW = hasNE || hasSW;

            WallOrientation orient = InferWallOrientationFromGraphic(inst.graphic, mat.extrusionTemplate);
            if (IsWallCornerGraphic(inst.graphic) || (connNWSE && connNESW))
            {
                orient = WallOrientation::Corner;
            }
            else if (connNWSE && !connNESW)
            {
                orient = WallOrientation::NWSE;
            }
            else if (connNESW && !connNWSE)
            {
                orient = WallOrientation::NESW;
            }

            if (orient == WallOrientation::NWSE)
            {
                builder.PushWallSlabNWSE(
                    cx, cyBottom, slabT, wallH, 0.01f, zBase, zTop,
                    !hasNW, !hasSE, albedoRgb, mat, flags, opaqueIndices);
            }
            else if (orient == WallOrientation::NESW)
            {
                builder.PushWallSlabNESW(
                    cx, cyBottom, slabT, wallH, 0.01f, zBase, zTop,
                    !hasSW, !hasNE, albedoRgb, mat, flags, opaqueIndices);
            }
            else if (orient == WallOrientation::Post)
            {
                builder.PushCornerPostAtSouth(
                    cx, cyBottom, slabT * 0.85f, wallH, 0.01f, zBase, zTop,
                    albedoRgb, mat, flags, opaqueIndices);
            }
            else
            {
                // L-corner union: flush W->S and S->E slabs joined seamlessly at S=(cx, cyBottom+22).
                builder.PushWallSlabNWSE(
                    cx, cyBottom, slabT, wallH, 0.01f, zBase, zTop,
                    !hasNW, false, albedoRgb, mat, flags, opaqueIndices);
                builder.PushWallSlabNESW(
                    cx, cyBottom, slabT, wallH, 0.01f, zBase, zTop,
                    false, !hasNE, albedoRgb, mat, flags, opaqueIndices);
            }
            ++builder.mesh->architecturalMeshCount;
            break;
        }

        case DioramaExtrusionTemplate::DoorwayArchFrame:
        {
            // Curated hollow doorway arch: two slender jambs + top lintel aligned to the
            // adjacent wall plane, keeping the central passage 100% open (ADR-006 §3 #3).
            const float archH = (inst.height > 0u) ? std::max(heightPx, 24.0f) : 68.0f;
            const float lintelH = std::min(14.0f, archH * 0.35f);
            const float jambH = std::max(12.0f, archH - lintelH);
            const float zJambTop = zBase + jambH * 0.25f;
            const float zArchTop = zBase + archH * 0.25f;

            const bool connNWSE =
                ctx.HasWallNear(lx - 1, ly, inst.z) || ctx.HasWallNear(lx + 1, ly, inst.z);
            const bool connNESW =
                ctx.HasWallNear(lx, ly - 1, inst.z) || ctx.HasWallNear(lx, ly + 1, inst.z);

            if (connNESW && !connNWSE)
            {
                // Align jambs & lintel along S->E edge ((cx, cyBottom+22) -> (cx+22, cyBottom))
                builder.PushIsoBox(
                    cx + 3.0f, cyBottom + 18.0f, 3.5f, 3.5f, jambH, 0.01f, zBase,
                    zJambTop, albedoRgb, mat, flags, opaqueIndices);
                builder.PushIsoBox(
                    cx + 19.0f, cyBottom + 2.0f, 3.5f, 3.5f, jambH, 0.01f, zBase,
                    zJambTop, albedoRgb, mat, flags, opaqueIndices);
                builder.PushWallSlabNESW(
                    cx, cyBottom - jambH, 5.0f, lintelH, 0.012f, zJambTop, zArchTop,
                    true, true, albedoRgb, mat, flags, opaqueIndices);
            }
            else
            {
                // Default / NW-SE alignment along W->S edge ((cx-22, cyBottom) -> (cx, cyBottom+22))
                builder.PushIsoBox(
                    cx - 19.0f, cyBottom + 2.0f, 3.5f, 3.5f, jambH, 0.01f, zBase,
                    zJambTop, albedoRgb, mat, flags, opaqueIndices);
                builder.PushIsoBox(
                    cx - 3.0f, cyBottom + 18.0f, 3.5f, 3.5f, jambH, 0.01f, zBase,
                    zJambTop, albedoRgb, mat, flags, opaqueIndices);
                builder.PushWallSlabNWSE(
                    cx, cyBottom - jambH, 5.0f, lintelH, 0.012f, zJambTop, zArchTop,
                    true, true, albedoRgb, mat, flags, opaqueIndices);
            }
            ++builder.mesh->architecturalMeshCount;
            break;
        }

        case DioramaExtrusionTemplate::ColumnPillar:
        {
            const float colH = (inst.height > 0u) ? std::max(heightPx, 16.0f) : 56.0f;
            builder.PushCornerPostAtSouth(
                cx, cyBottom, 6.0f, colH, 0.01f, zBase, zBase + colH * 0.25f,
                albedoRgb, mat, flags, opaqueIndices);
            ++builder.mesh->architecturalMeshCount;
            break;
        }

        case DioramaExtrusionTemplate::BridgeDeck:
        {
            const float deckH = std::max(6.0f, std::min(heightPx, 20.0f));
            builder.PushIsoBox(
                cx, cyBottom, 22.0f, 22.0f, deckH, 0.01f, zBase, zBase + deckH * 0.25f,
                albedoRgb, mat, flags, opaqueIndices);
            ++builder.mesh->architecturalMeshCount;
            break;
        }

        case DioramaExtrusionTemplate::RoofSlope:
        {
            // Continuous smooth-plane roof tile aligned to UO's true roof sprite surface
            // (+20..23px above cyBottom) with shared bit-exact corner elevations across
            // adjacent roof tiles, zero per-tile dome bumps, and 1.5px free-eave inset so
            // scalloped roof shingles never show washboard row banding or double-edge ghosting.
            const float zC = ComputeRoofSurfaceZ(inst.z, heightPx);
            const float baseScreenY = float(worldTileX + worldTileY) * 22.0f;

            float zXm = zC, zXp = zC, zYm = zC, zYp = zC;
            const bool hasXm = ctx.GetRoofNear(lx - 1, ly, zC, &zXm);
            const bool hasXp = ctx.GetRoofNear(lx + 1, ly, zC, &zXp);
            const bool hasYm = ctx.GetRoofNear(lx, ly - 1, zC, &zYm);
            const bool hasYp = ctx.GetRoofNear(lx, ly + 1, zC, &zYp);

            float dzDx = 0.0f;
            if (hasXm && hasXp)
            {
                const float dL = zC - zXm;
                const float dR = zXp - zC;
                // Only extrapolate monotonic slope; gable ridges & valleys bend cleanly at the center.
                if (dL * dR > 0.0f)
                {
                    dzDx = 0.5f * (zXp - zXm);
                }
            }
            else if (hasXp)
            {
                dzDx = zXp - zC;
            }
            else if (hasXm)
            {
                dzDx = zC - zXm;
            }

            float dzDy = 0.0f;
            if (hasYm && hasYp)
            {
                const float dU = zC - zYm;
                const float dD = zYp - zC;
                if (dU * dD > 0.0f)
                {
                    dzDy = 0.5f * (zYp - zYm);
                }
            }
            else if (hasYp)
            {
                dzDy = zYp - zC;
            }
            else if (hasYm)
            {
                dzDy = zC - zYm;
            }

            auto evalCornerZ = [&](int sx, int sy) -> float {
                float xPart = 0.5f * float(sx) * dzDx;
                if (sx < 0 && hasXm) xPart = 0.5f * (zXm - zC);
                else if (sx > 0 && hasXp) xPart = 0.5f * (zXp - zC);

                float yPart = 0.5f * float(sy) * dzDy;
                if (sy < 0 && hasYm) yPart = 0.5f * (zYm - zC);
                else if (sy > 0 && hasYp) yPart = 0.5f * (zYp - zC);

                return zC + xPart + yPart;
            };

            const float zN = evalCornerZ(-1, -1);
            const float zE = evalCornerZ(+1, -1);
            const float zS = evalCornerZ(+1, +1);
            const float zW = evalCornerZ(-1, +1);

            // Inset ONLY outer free eave edges by 1.5px along the missing-neighbor axis so
            // interior shared tile edges stay 100% sealed bit-for-bit while outer scalloped
            // roof edges never bleed roof G-Buffer depth/normals onto walls or grass behind them.
            constexpr float kOuterInset = 1.5f;
            auto makeCorner = [&](int sx, int sy, float cornerZ, float outP[3]) {
                // Nominal diamond offsets: N=(0,-22), E=(+22,0), S=(0,+22), W=(-22,0)
                // Unit tile-grid axes in screen XY: +tx -> (+22,+22), +ty -> (-22,+22)
                const bool missingX = (sx < 0) ? !hasXm : !hasXp;
                const bool missingY = (sy < 0) ? !hasYm : !hasYp;
                const float ix = missingX ? (-float(sx) * kOuterInset) : 0.0f;
                const float iy = missingY ? (-float(sy) * kOuterInset) : 0.0f;
                const float offX = float(sx - sy) * 11.0f + (ix - iy);
                const float offY = float(sx + sy) * 11.0f + (ix + iy);
                const float px = cx + offX;
                const float py = baseScreenY + offY - cornerZ * 4.0f;
                outP[0] = px;
                outP[1] = py;
                outP[2] = MetricDepthKey(py, cornerZ, 0.02f);
            };

            float pEaveN[3], pEaveE[3], pEaveS[3], pEaveW[3];
            makeCorner(-1, -1, zN, pEaveN);
            makeCorner(+1, -1, zE, pEaveE);
            makeCorner(+1, +1, zS, pEaveS);
            makeCorner(-1, +1, zW, pEaveW);

            const float centerY = baseScreenY - zC * 4.0f;
            const float pCenter[3] = { cx, centerY, MetricDepthKey(centerY, zC, 0.02f) };

            // True continuous roof slope normal in metric-3D (gently softened toward +Z so
            // shadow-side roof pitches remain legible and never washboard-band across rows).
            const float tX[3] = { 22.0f, 22.0f, ((zE + zS) - (zN + zW)) * 2.0f };
            const float tY[3] = { -22.0f, 22.0f, ((zW + zS) - (zN + zE)) * 2.0f };
            float nRoof[3] = { 0.0f, 0.0f, 1.0f };
            Cross3(tX, tY, nRoof);
            if (nRoof[2] < 0.0f)
            {
                nRoof[0] = -nRoof[0];
                nRoof[1] = -nRoof[1];
                nRoof[2] = -nRoof[2];
            }
            Normalize3(nRoof);
            nRoof[0] *= 0.55f;
            nRoof[1] *= 0.55f;
            nRoof[2] = nRoof[2] * 0.55f + 0.45f;
            Normalize3(nRoof);

            auto pushSlopeTri = [&](const float a[3], const float b[3], const float c[3],
                                    float zA, float zB, float zCtri) {
                const uint32_t va = builder.PushVertex(
                    a[0], a[1], a[2], nRoof, 0.5f, 0.5f, albedoRgb, 1.0f, mat, 1.0f, zA, flags);
                const uint32_t vb = builder.PushVertex(
                    b[0], b[1], b[2], nRoof, 0.0f, 1.0f, albedoRgb, 1.0f, mat, 0.98f, zB, flags);
                const uint32_t vc = builder.PushVertex(
                    c[0], c[1], c[2], nRoof, 1.0f, 1.0f, albedoRgb, 1.0f, mat, 0.98f, zCtri, flags);
                builder.PushTri(va, vb, vc, opaqueIndices);
            };

            pushSlopeTri(pCenter, pEaveN, pEaveE, zC, zN, zE);
            pushSlopeTri(pCenter, pEaveE, pEaveS, zC, zE, zS);
            pushSlopeTri(pCenter, pEaveS, pEaveW, zC, zS, zW);
            pushSlopeTri(pCenter, pEaveW, pEaveN, zC, zW, zN);
            ++builder.mesh->architecturalMeshCount;
            break;
        }

        case DioramaExtrusionTemplate::OrientedPbrCard:
        default:
        {
            // OrientedPbrCard covers foliage/trees and irregular small props (rocks, crates,
            // statues, braziers). Do NOT write an opaque rectangular billboard into the G-Buffer
            // (`opaqueIndices`) — doing so overwrites transparent grass/flower depth around the
            // sprite silhouette and causes the 3D shadow proxy to self-shadow onto the flat card
            // (stamping sharp jagged diamond/box artifacts over open grass and foliage!).
            // Foliage shadow proxies are deduplicated and bridged per-tile after the main loop.
            ++builder.mesh->architecturalMeshCount;

            if (mat.castsShadow && !mat.isFoliage)
            {
                // Compact tapered shadow caster volume for solid props sized proportionally
                // to the tile's actual height (never inflated to a giant 24px box for tiny clutter).
                const float propH = std::max(heightPx, 8.0f);
                const float halfW = std::min(11.0f, std::max(5.5f, propH * 0.22f));
                builder.PushIsoBox(
                    cx,
                    cyBottom,
                    halfW,
                    halfW * 0.85f,
                    propH * 0.85f,
                    0.01f,
                    zBase,
                    zBase + propH * 0.2125f,
                    albedoRgb,
                    mat,
                    proxyFlags | kDioramaVertexFlag_CastsShadow,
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
    // 1. 8x8 Terrain Quads with Smooth Shared-Corner Normals & Cliff Skirts
    // -----------------------------------------------------------------------
    // Build a shared 9x9 corner height grid so adjacent terrain tiles share identical
    // smooth vertex normals across tile edges and quad diagonals (no faceted triangles).
    float cornerZ[kDioramaChunkTiles + 1][kDioramaChunkTiles + 1] = {};
    bool hasCornerZ[kDioramaChunkTiles + 1][kDioramaChunkTiles + 1] = {};
    for (int32_t lx = 0; lx < kDioramaChunkTiles; ++lx)
    {
        for (int32_t ly = 0; ly < kDioramaChunkTiles; ++ly)
        {
            const DioramaLandCell &cell = input.land[lx][ly];
            if (cell.ignored)
            {
                continue;
            }
            cornerZ[lx][ly] = float(cell.z);
            hasCornerZ[lx][ly] = true;
            cornerZ[lx + 1][ly] = float(cell.zX1);
            hasCornerZ[lx + 1][ly] = true;
            cornerZ[lx][ly + 1] = float(cell.zY1);
            hasCornerZ[lx][ly + 1] = true;
            cornerZ[lx + 1][ly + 1] = float(cell.zX1Y1);
            hasCornerZ[lx + 1][ly + 1] = true;
        }
    }

    float cornerNormal[kDioramaChunkTiles + 1][kDioramaChunkTiles + 1][3] = {};
    for (int32_t gx = 0; gx <= kDioramaChunkTiles; ++gx)
    {
        for (int32_t gy = 0; gy <= kDioramaChunkTiles; ++gy)
        {
            if (!hasCornerZ[gx][gy])
            {
                cornerNormal[gx][gy][0] = 0.0f;
                cornerNormal[gx][gy][1] = 0.0f;
                cornerNormal[gx][gy][2] = 1.0f;
                continue;
            }
            const int32_t gxL = (gx > 0 && hasCornerZ[gx - 1][gy]) ? (gx - 1) : gx;
            const int32_t gxR = (gx < kDioramaChunkTiles && hasCornerZ[gx + 1][gy]) ? (gx + 1) : gx;
            const int32_t gyU = (gy > 0 && hasCornerZ[gx][gy - 1]) ? (gy - 1) : gy;
            const int32_t gyD = (gy < kDioramaChunkTiles && hasCornerZ[gx][gy + 1]) ? (gy + 1) : gy;
            const float spanX = float(gxR - gxL);
            const float spanY = float(gyD - gyU);
            const float dzX =
                (spanX > 0.0f) ? ((cornerZ[gxR][gy] - cornerZ[gxL][gy]) * 4.0f / spanX) : 0.0f;
            const float dzY =
                (spanY > 0.0f) ? ((cornerZ[gx][gyD] - cornerZ[gx][gyU]) * 4.0f / spanY) : 0.0f;
            const float tX[3] = { 22.0f, 22.0f, dzX };
            const float tY[3] = { -22.0f, 22.0f, dzY };
            float n[3] = { 0.0f, 0.0f, 1.0f };
            Cross3(tX, tY, n);
            if (n[2] < 0.0f)
            {
                n[0] = -n[0];
                n[1] = -n[1];
                n[2] = -n[2];
            }
            Normalize3(n);
            cornerNormal[gx][gy][0] = n[0];
            cornerNormal[gx][gy][1] = n[1];
            cornerNormal[gx][gy][2] = n[2];
        }
    }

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

            // Exact UO stretched-land isometric diamond vertex coordinates with continuous
            // MetricDepthKey so shared corners match bit-for-bit across adjacent tiles and
            // flat ground reconstructs to exact hPx == 4*z (zero sawtooth steps in GTAO/PCSS).
            const float yN = centerPxY - 22.0f - zN * 4.0f;
            const float yE = centerPxY - zE * 4.0f;
            const float yS = centerPxY + 22.0f - zS * 4.0f;
            const float yW = centerPxY - zW * 4.0f;

            const float pN[3] = { centerPxX,         yN, MetricDepthKey(yN, zN, -0.01f) };
            const float pE[3] = { centerPxX + 22.0f, yE, MetricDepthKey(yE, zE, -0.01f) };
            const float pS[3] = { centerPxX,         yS, MetricDepthKey(yS, zS, -0.01f) };
            const float pW[3] = { centerPxX - 22.0f, yW, MetricDepthKey(yW, zW, -0.01f) };

            const float *nN = cornerNormal[lx][ly];
            const float *nE = cornerNormal[lx + 1][ly];
            const float *nS = cornerNormal[lx + 1][ly + 1];
            const float *nW = cornerNormal[lx][ly + 1];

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
                    float nCliffSW[3] = { -0.32f, 0.32f, 0.89f };
                    Normalize3(nCliffSW);
                    builder.PushCliffSkirt(
                        pW[0], pW[1], floorW,
                        pS[0], pS[1], floorS,
                        -0.012f, nCliffSW, zW, zS, minZ, cliffMat, opaqueIndices);
                    emittedIntraSW = true;
                }
                if (zS > minZ + 0.5f || zE > minZ + 0.5f)
                {
                    float nCliffSE[3] = { 0.32f, 0.32f, 0.89f };
                    Normalize3(nCliffSE);
                    builder.PushCliffSkirt(
                        pS[0], pS[1], floorS,
                        pE[0], pE[1], floorE,
                        -0.012f, nCliffSE, zS, zE, minZ, cliffMat, opaqueIndices);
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
                    float nCliffE[3] = { 0.32f, 0.32f, 0.89f };
                    Normalize3(nCliffE);
                    builder.PushCliffSkirt(
                        pE[0], pE[1], std::max(pE[1], floorE),
                        pS[0], pS[1], std::max(pS[1], floorS),
                        -0.014f, nCliffE, zE, zS, neighZ, cliffMat, opaqueIndices);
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
                    float nCliffW[3] = { -0.32f, 0.32f, 0.89f };
                    Normalize3(nCliffW);
                    builder.PushCliffSkirt(
                        pW[0], pW[1], std::max(pW[1], floorW),
                        pS[0], pS[1], std::max(pS[1], floorS),
                        -0.014f, nCliffW, zW, zS, neighZ, cliffMat, opaqueIndices);
                }
            }
        }
    }

    // -----------------------------------------------------------------------
    // 2. Statics & CMultiObject Architectural Extrusions (with Roof Cutaway!)
    // -----------------------------------------------------------------------
    struct VisibleStaticEntry
    {
        size_t index;
        DioramaMaterialParams mat;
    };
    std::vector<VisibleStaticEntry> visibleStatics;
    visibleStatics.reserve(input.statics.size());

    ChunkArchContext archCtx;
    archCtx.Clear();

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

        const int32_t lx = int32_t(inst.localX);
        const int32_t ly = int32_t(inst.localY);
        if (mat.isWall || mat.isDoorway)
        {
            archCtx.AddWall(lx, ly, inst.z);
        }
        if (mat.isRoof && mat.extrusionTemplate == DioramaExtrusionTemplate::RoofSlope)
        {
            const float hUnits = (inst.height > 0u) ? float(inst.height) : 4.0f;
            const float heightPx = std::max(4.0f, hUnits * 4.0f);
            archCtx.AddRoof(lx, ly, ComputeRoofSurfaceZ(inst.z, heightPx));
        }
        if (mat.isFoliage && mat.castsShadow &&
            mat.extrusionTemplate == DioramaExtrusionTemplate::OrientedPbrCard)
        {
            archCtx.AddFoliage(lx, ly, inst, mat);
        }

        VisibleStaticEntry entry;
        entry.index = i;
        entry.mat = mat;
        visibleStatics.push_back(entry);
    }

    for (size_t v = 0u; v < visibleStatics.size(); ++v)
    {
        const DioramaStaticInstance &inst = input.statics[visibleStatics[v].index];
        const int32_t lx = int32_t(inst.localX);
        const int32_t ly = int32_t(inst.localY);
        const int32_t worldTileX = baseTileX + lx;
        const int32_t worldTileY = baseTileY + ly;
        EmitStaticArchitecture(
            builder,
            archCtx,
            inst,
            visibleStatics[v].mat,
            lx,
            ly,
            worldTileX,
            worldTileY,
            opaqueIndices,
            shadowProxyIndices);
    }

    // -----------------------------------------------------------------------
    // 3. Deduplicated, Bridged Tree & Shrub Shadow Proxies (Zero Sawtooth)
    // -----------------------------------------------------------------------
    // Propagate tall-tree height across horizontally adjacent multi-tile tree strips
    // along the screen-X diagonal (lx + 1, ly - 1) so outer leaf overhang tiles (h=2)
    // inherit the parent tree's elevated canopy height instead of dropping to ground level.
    for (int pass = 0; pass < kDioramaChunkTiles; ++pass)
    {
        for (int32_t lx = 0; lx < kDioramaChunkTiles; ++lx)
        {
            for (int32_t ly = 0; ly < kDioramaChunkTiles; ++ly)
            {
                ChunkArchContext::FoliageCell &fc = archCtx.foliage[lx][ly];
                if (!fc.hasFoliage)
                {
                    continue;
                }
                const int32_t adj[2][2] = { { lx - 1, ly + 1 }, { lx + 1, ly - 1 } };
                for (int a = 0; a < 2; ++a)
                {
                    const int32_t nx = adj[a][0];
                    const int32_t ny = adj[a][1];
                    if (archCtx.HasFoliageNear(nx, ny, fc.baseZ))
                    {
                        const ChunkArchContext::FoliageCell &nb = archCtx.foliage[nx][ny];
                        if (nb.maxHeightUnits > fc.maxHeightUnits)
                        {
                            fc.maxHeightUnits = nb.maxHeightUnits;
                        }
                        if (nb.hasTallTree)
                        {
                            fc.hasTallTree = true;
                        }
                    }
                }
            }
        }
    }

    for (int32_t lx = 0; lx < kDioramaChunkTiles; ++lx)
    {
        for (int32_t ly = 0; ly < kDioramaChunkTiles; ++ly)
        {
            const ChunkArchContext::FoliageCell &fc = archCtx.foliage[lx][ly];
            if (!fc.hasFoliage)
            {
                continue;
            }
            const bool hasLeft = archCtx.HasFoliageNear(lx - 1, ly + 1, fc.baseZ);
            const bool hasRight = archCtx.HasFoliageNear(lx + 1, ly - 1, fc.baseZ);
            const bool isMultiTile = hasLeft || hasRight;
            const bool isChunkEdge =
                (lx == 0 || lx == kDioramaChunkTiles - 1 ||
                 ly == 0 || ly == kDioramaChunkTiles - 1);
            // Leaves-only tiles (fol=1, imp=0, h<=4) are elevated canopy overhang strips
            // (possibly split across an 8x8 chunk boundary from their trunk).
            const bool isOverhangLeavesOnly =
                fc.hasLeavesFlag && !fc.hasTrunk && fc.maxHeightUnits <= 4u;
            const bool isTallTree = fc.hasTallTree || isMultiTile || isOverhangLeavesOnly;
            const bool isLowShrub = !isTallTree && (fc.maxHeightUnits <= 8u);

            const float rawHeightPx =
                (fc.maxHeightUnits > 0u) ? (float(fc.maxHeightUnits) * 4.0f) : 16.0f;
            const float canopyH =
                isLowShrub ? std::max(rawHeightPx, 16.0f) : std::max(rawHeightPx, 76.0f);

            // Emit grounded trunk ONLY on actual trunk tiles (impassable trunk or isolated
            // single-tile tall tree), never on overhanging outer canopy strips.
            const bool emitTrunk =
                !isLowShrub && (fc.hasTrunk || (!isMultiTile && !isOverhangLeavesOnly));

            float rX = 21.0f;
            float rY = 19.0f;
            if (isLowShrub)
            {
                rX = 13.0f;
                rY = 11.0f;
            }
            else if (isMultiTile || isOverhangLeavesOnly)
            {
                // Slightly widen horizontally so multi-tile tree canopies merge smoothly
                // (even across 8x8 chunk borders) while tapering outer end caps organically.
                const bool isEndCap = (hasLeft != hasRight) && !isChunkEdge;
                rX = isChunkEdge ? 26.0f : (isEndCap ? 21.0f : 25.0f);
                rY = isEndCap ? 17.5f : 21.0f;
            }

            const int32_t worldTileX = baseTileX + lx;
            const int32_t worldTileY = baseTileY + ly;
            const float cx = float(worldTileX - worldTileY) * 22.0f;
            const float cyBottom =
                float(worldTileX + worldTileY) * 22.0f - float(fc.baseZ) * 4.0f;
            const uint32_t proxyFlags =
                MaterialFlagsFromParams(fc.mat, false, true) | kDioramaVertexFlag_CastsShadow;

            builder.PushRoundedTreeShadowProxy(
                cx,
                cyBottom,
                rX,
                rY,
                canopyH,
                float(fc.baseZ),
                emitTrunk,
                isLowShrub,
                fc.albedoRgb,
                fc.mat,
                proxyFlags,
                shadowProxyIndices);

            // Bridge seamlessly to the adjacent right-hand canopy tile along screen-X (lx+1, ly-1)
            // so wide multi-tile tree crowns cast one smooth, continuous, notch-free shadow.
            if (!isLowShrub && hasRight)
            {
                const ChunkArchContext::FoliageCell &fcR = archCtx.foliage[lx + 1][ly - 1];
                const int32_t rWorldX = baseTileX + (lx + 1);
                const int32_t rWorldY = baseTileY + (ly - 1);
                const float cxR = float(rWorldX - rWorldY) * 22.0f;
                const float cyBotR =
                    float(rWorldX + rWorldY) * 22.0f - float(fcR.baseZ) * 4.0f;
                const float bridgeH = std::max(canopyH, float(fcR.maxHeightUnits) * 4.0f);
                builder.PushCanopySpanBridge(
                    cx,
                    cyBottom,
                    float(fc.baseZ),
                    cxR,
                    cyBotR,
                    float(fcR.baseZ),
                    rY,
                    bridgeH,
                    fc.albedoRgb,
                    fc.mat,
                    proxyFlags,
                    shadowProxyIndices);
            }
        }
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
