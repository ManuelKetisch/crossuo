// SPDX-License-Identifier: AGPL-3.0-or-later
// CrossUO Phase 4 / MOD-033 (ADR-003): Standalone C++14 unit test for DXT5nm
// normal pack/unpack + Z-reconstruction, stock-tile flat-normal zero-seam
// parity, orbiting point-light directional N.L relief, roughness-modulated
// specular (_e.a), and selective HDR emissive bloom radiance (_e.rgb).
//
// Compile & run standalone:
//   clang++ -std=c++14 -fno-rtti -fno-exceptions -Wall -Wextra -Wshadow -Werror \
//     -I"$SANDBOX_ROOT/crossuo" -I"$SANDBOX_ROOT/crossuo/src" \
//     "$SANDBOX_ROOT/crossuo/tests/hd_normal_pack_test.cpp" -o /tmp/hd_normal_pack_test \
//     && /tmp/hd_normal_pack_test

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "Renderer/RenderCommands.h"

namespace
{

struct Vec3
{
    float x;
    float y;
    float z;
};

struct Vec4
{
    float x;
    float y;
    float z;
    float w;
};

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

static inline float LerpF(float a, float b, float t)
{
    return a + (b - a) * t;
}

static inline float Dot3(const Vec3 &a, const Vec3 &b)
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

static inline float Length3(const Vec3 &v)
{
    return sqrtf(v.x * v.x + v.y * v.y + v.z * v.z);
}

static inline Vec3 Normalize3(const Vec3 &v)
{
    const float len = Length3(v);
    if (len <= 1e-8f)
    {
        return { 0.0f, 0.0f, 1.0f };
    }
    return { v.x / len, v.y / len, v.z / len };
}

static inline bool IsFinite3(const Vec3 &v)
{
    return isfinite(v.x) && isfinite(v.y) && isfinite(v.z);
}

// ---------------------------------------------------------------------------
// Reference shader math mirrored 1:1 with shaderbuilder.c & hd2d_world.metal
// ---------------------------------------------------------------------------

// Packs a tangent-space normal into DXT5nm RGBA channels (X -> Alpha, Y -> Green, R=0, B=0).
static Vec4 PackDXT5nmSample(const Vec3 &n)
{
    const float a = ClampF(n.x * 0.5f + 0.5f, 0.0f, 1.0f);
    const float g = ClampF(n.y * 0.5f + 0.5f, 0.0f, 1.0f);
    return { 0.0f, g, 0.0f, a };
}

// Packs a tangent-space normal into standard RGBA8/ASTC RGB channels.
static Vec4 PackRGBNormalSample(const Vec3 &n)
{
    return {
        ClampF(n.x * 0.5f + 0.5f, 0.0f, 1.0f),
        ClampF(n.y * 0.5f + 0.5f, 0.0f, 1.0f),
        ClampF(n.z * 0.5f + 0.5f, 0.0f, 1.0f),
        1.0f
    };
}

// Mirrors decodeNormalSample() in shaderbuilder.c & decode_world_normal() in hd2d_world.metal.
static Vec3 DecodeNormalSample(const Vec4 &raw, bool isDxt5nm)
{
    Vec3 n;
    if (isDxt5nm)
    {
        const float nx = raw.w * 2.0f - 1.0f;
        const float ny = raw.y * 2.0f - 1.0f;
        const float radicand = 1.0f - (nx * nx + ny * ny);
        const float nz = sqrtf(radicand > 0.0f ? radicand : 0.0f);
        n = { nx, ny, nz };
    }
    else if (raw.z < 0.05f)
    {
        const float nx = raw.x * 2.0f - 1.0f;
        const float ny = raw.y * 2.0f - 1.0f;
        const float radicand = 1.0f - (nx * nx + ny * ny);
        const float nz = sqrtf(radicand > 0.0f ? radicand : 0.0f);
        n = { nx, ny, nz };
    }
    else
    {
        n = { raw.x * 2.0f - 1.0f, raw.y * 2.0f - 1.0f, raw.z * 2.0f - 1.0f };
    }
    n.z += 1e-5f;
    return Normalize3(n);
}

struct MaterialShadeResult
{
    float diffuseFactor;
    Vec3 specularRgb;
    Vec3 emissiveRgb;
    Vec3 finalRgb;
};

// Mirrors the exact MOD-033 GL3 & Metal fragment shader equations.
static MaterialShadeResult EvaluateMaterialShading(
    const Vec3 &albedo,
    const Vec3 &mapN,
    const Vec4 &rawE,
    const Vec3 &sunDir,
    const Vec4 &domLightDirAndWeight,
    const Vec4 &domLightColorAndSpec)
{
    const float sunLen = Length3(sunDir);
    const Vec3 sunBase = (sunLen > 0.0001f)
                             ? Vec3{ sunDir.x / sunLen, sunDir.y / sunLen, sunDir.z / sunLen }
                             : Normalize3({ -1.0f, -1.0f, 0.5f });
    const Vec3 sunL = Normalize3({ sunBase.x, sunBase.y, (sunBase.z > 0.35f) ? sunBase.z : 0.35f });
    const float sunNdotL = (Dot3(mapN, sunL) > 0.0f) ? Dot3(mapN, sunL) : 0.0f;
    const float sunFlat = (sunL.z > 0.25f) ? sunL.z : 0.25f;
    const float sunRatio = ClampF(sunNdotL / sunFlat, 0.35f, 1.55f);

    const float domW = ClampF(domLightDirAndWeight.w, 0.0f, 0.90f);
    Vec3 domL = sunL;
    float diffuseFactor = sunRatio;
    if (domW > 0.001f)
    {
        domL = Normalize3({ domLightDirAndWeight.x,
                            domLightDirAndWeight.y,
                            (domLightDirAndWeight.z > 0.35f) ? domLightDirAndWeight.z : 0.35f });
        const float domNdotL = (Dot3(mapN, domL) > 0.0f) ? Dot3(mapN, domL) : 0.0f;
        const float domFlat = (domL.z > 0.25f) ? domL.z : 0.25f;
        const float domRatio = ClampF(domNdotL / domFlat, 0.35f, 1.75f);
        diffuseFactor = LerpF(sunRatio, domRatio, ClampF(domW, 0.0f, 0.85f));
    }

    const float roughness = ClampF(rawE.w, 0.08f, 1.0f);
    const float smoothness = 1.0f - roughness;
    Vec3 specTerm = { 0.0f, 0.0f, 0.0f };
    if (smoothness > 0.001f)
    {
        const Vec3 specL = (domW > 0.05f)
                               ? Normalize3({ LerpF(sunL.x, domL.x, domW),
                                              LerpF(sunL.y, domL.y, domW),
                                              LerpF(sunL.z, domL.z, domW) })
                               : sunL;
        const Vec3 halfV = Normalize3({ specL.x, specL.y, specL.z + 1.0f });
        const float ndoth = (Dot3(mapN, halfV) > 0.0f) ? Dot3(mapN, halfV) : 0.0f;
        const float s2 = smoothness * smoothness;
        const float specPow = LerpF(8.0f, 96.0f, s2);
        const float specGain = s2 * 0.65f * ((domLightColorAndSpec.w > 0.5f) ? domLightColorAndSpec.w : 0.5f);
        const float cMix = ClampF(domW, 0.0f, 0.85f);
        const Vec3 specCol = {
            LerpF(1.0f, domLightColorAndSpec.x, cMix),
            LerpF(0.96f, domLightColorAndSpec.y, cMix),
            LerpF(0.90f, domLightColorAndSpec.z, cMix)
        };
        const float specVal = powf(ndoth, specPow) * specGain;
        specTerm = { specCol.x * specVal, specCol.y * specVal, specCol.z * specVal };
    }

    const float er = (rawE.x > 0.015f) ? ((rawE.x - 0.015f) / 0.985f) : 0.0f;
    const float eg = (rawE.y > 0.015f) ? ((rawE.y - 0.015f) / 0.985f) : 0.0f;
    const float eb = (rawE.z > 0.015f) ? ((rawE.z - 0.015f) / 0.985f) : 0.0f;
    const Vec3 emisTerm = {
        ClampF(er * 2.25f, 0.0f, 16.0f),
        ClampF(eg * 2.25f, 0.0f, 16.0f),
        ClampF(eb * 2.25f, 0.0f, 16.0f)
    };

    const Vec3 finalRgb = {
        ClampF(albedo.x * diffuseFactor + specTerm.x + emisTerm.x, 0.0f, 16.0f),
        ClampF(albedo.y * diffuseFactor + specTerm.y + emisTerm.y, 0.0f, 16.0f),
        ClampF(albedo.z * diffuseFactor + specTerm.z + emisTerm.z, 0.0f, 16.0f)
    };

    return { diffuseFactor, specTerm, emisTerm, finalRgb };
}

int g_failures = 0;

#define CHECK(cond, msg)                                                                           \
    do                                                                                             \
    {                                                                                              \
        if (!(cond))                                                                               \
        {                                                                                          \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg);                        \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

void TestDxt5nmPackUnpackAndNaNSafety()
{
    // 1. Flat normal (0, 0, 1)
    {
        const Vec4 packed = PackDXT5nmSample({ 0.0f, 0.0f, 1.0f });
        CHECK(fabsf(packed.x) < 1e-6f && fabsf(packed.z) < 1e-6f, "DXT5nm keeps R=0, B=0");
        const Vec3 dec = DecodeNormalSample(packed, true);
        CHECK(fabsf(dec.x) < 1e-4f && fabsf(dec.y) < 1e-4f && fabsf(dec.z - 1.0f) < 1e-4f,
              "DXT5nm flat normal roundtrips to (0, 0, 1)");
    }

    // 2. Unit-length sloped & diagonal normals across all 4 quadrants
    const Vec3 samples[] = {
        Normalize3({ 0.6f, 0.0f, 0.8f }),
        Normalize3({ -0.6f, 0.0f, 0.8f }),
        Normalize3({ 0.0f, 0.6f, 0.8f }),
        Normalize3({ 0.0f, -0.6f, 0.8f }),
        Normalize3({ 0.5f, -0.5f, 0.70710678f }),
        Normalize3({ -0.7f, 0.7f, 0.14142136f }), // grazing angle near xy^2 == 0.98
        Normalize3({ 0.999f, 0.0f, 0.04471f }),   // extreme grazing angle
    };
    for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); ++i)
    {
        const Vec4 packed = PackDXT5nmSample(samples[i]);
        const Vec3 dec = DecodeNormalSample(packed, true);
        CHECK(IsFinite3(dec), "DXT5nm decoded normal is finite");
        CHECK(fabsf(Length3(dec) - 1.0f) < 1e-4f, "DXT5nm decoded normal is unit-length");
        CHECK(fabsf(dec.x - samples[i].x) < 1e-3f && fabsf(dec.y - samples[i].y) < 1e-3f &&
                  fabsf(dec.z - samples[i].z) < 1e-3f,
              "DXT5nm Z-reconstruction matches original unit normal");

        // Also verify RGB/ASTC decode parity
        const Vec4 packedRgb = PackRGBNormalSample(samples[i]);
        const Vec3 decRgb = DecodeNormalSample(packedRgb, false);
        CHECK(fabsf(decRgb.x - samples[i].x) < 1e-3f && fabsf(decRgb.y - samples[i].y) < 1e-3f &&
                  fabsf(decRgb.z - samples[i].z) < 1e-3f,
              "RGB/ASTC normal decode matches original unit normal");
    }

    // 3. Clamped negative radicand NaN safety when XY corners exceed unit disk (|xy|^2 = 2.0 > 1.0)
    {
        const Vec4 cornerRaw = { 0.0f, 1.0f, 0.0f, 1.0f }; // nx=+1, ny=+1 -> 1 - dot(xy,xy) = -1
        const Vec3 dec = DecodeNormalSample(cornerRaw, true);
        CHECK(IsFinite3(dec), "negative radicand in DXT5nm never produces NaN/Inf");
        CHECK(fabsf(Length3(dec) - 1.0f) < 1e-4f, "clamped grazing normal remains unit-length");
        CHECK(dec.z >= 0.0f, "clamped normal keeps non-negative Z");
    }

    // 4. 2-channel RG normal fallback (B == 0 in ASTC/RG8)
    {
        const Vec4 rgRaw = { 0.8f, 0.5f, 0.0f, 1.0f }; // nx=+0.6, ny=0.0, B=0 -> reconstruct nz=0.8
        const Vec3 dec = DecodeNormalSample(rgRaw, false);
        CHECK(fabsf(dec.x - 0.6f) < 1e-3f && fabsf(dec.y) < 1e-3f && fabsf(dec.z - 0.8f) < 1e-3f,
              "2-channel RG normal map reconstructs Z cleanly");
    }
}

void TestFlatNormalZeroSeamParity()
{
    const Vec3 flatN = { 0.0f, 0.0f, 1.0f };
    const Vec4 neutralE = { 0.0f, 0.0f, 0.0f, 1.0f }; // zero emissive, roughness = 1.0
    const Vec3 albedo = { 0.72f, 0.58f, 0.44f };
    const Vec3 sunAngles[] = {
        { -1.0f, -1.0f, 0.5f },
        { 0.9f, -0.4f, 0.25f },
        { 0.0f, 1.0f, 0.8f },
        { -0.2f, 0.3f, 0.95f },
    };

    for (size_t s = 0; s < sizeof(sunAngles) / sizeof(sunAngles[0]); ++s)
    {
        for (int deg = 0; deg < 360; deg += 45)
        {
            const float rad = float(deg) * 3.14159265f / 180.0f;
            const Vec4 domDir = { cosf(rad) * 0.8f, sinf(rad) * 0.8f, 0.6f, 0.85f };
            const Vec4 domCol = { 1.0f, 0.62f, 0.24f, 1.25f };
            const MaterialShadeResult res =
                EvaluateMaterialShading(albedo, flatN, neutralE, sunAngles[s], domDir, domCol);

            CHECK(fabsf(res.diffuseFactor - 1.0f) < 1e-5f,
                  "flat normal (0,0,1) diffuseFactor MUST equal 1.0 (zero seam beside stock tiles)");
            CHECK(fabsf(res.specularRgb.x) < 1e-6f && fabsf(res.specularRgb.y) < 1e-6f &&
                      fabsf(res.specularRgb.z) < 1e-6f,
                  "neutral _e.a=1.0 produces zero specular seam");
            CHECK(fabsf(res.emissiveRgb.x) < 1e-6f && fabsf(res.emissiveRgb.y) < 1e-6f &&
                      fabsf(res.emissiveRgb.z) < 1e-6f,
                  "neutral _e.rgb=0 produces zero emissive lift");
            CHECK(fabsf(res.finalRgb.x - albedo.x) < 1e-5f &&
                      fabsf(res.finalRgb.y - albedo.y) < 1e-5f &&
                      fabsf(res.finalRgb.z - albedo.z) < 1e-5f,
                  "flat HD tile matches stock 1x tile brightness bit-for-bit");
        }
    }
}

void TestOrbitingPointLightReliefAsymmetry()
{
    const Vec3 albedo = { 0.6f, 0.6f, 0.6f };
    const Vec4 matteE = { 0.0f, 0.0f, 0.0f, 1.0f };
    const Vec3 overheadSun = { 0.0f, 0.0f, 1.0f };
    const Vec4 warmTorch = { 1.0f, 0.62f, 0.24f, 1.15f };

    const Vec3 nEast = Normalize3({ 0.7f, 0.0f, 0.7141428f });
    const Vec3 nWest = Normalize3({ -0.7f, 0.0f, 0.7141428f });
    const Vec3 nNorth = Normalize3({ 0.0f, -0.7f, 0.7141428f });
    const Vec3 nSouth = Normalize3({ 0.0f, 0.7f, 0.7141428f });

    // Light to the East (+X)
    const Vec4 lightEast = { 0.8f, 0.0f, 0.6f, 0.85f };
    const MaterialShadeResult eastLitByEast =
        EvaluateMaterialShading(albedo, nEast, matteE, overheadSun, lightEast, warmTorch);
    const MaterialShadeResult westLitByEast =
        EvaluateMaterialShading(albedo, nWest, matteE, overheadSun, lightEast, warmTorch);
    CHECK(eastLitByEast.diffuseFactor > 1.25f, "east-facing bevel brightens under east light");
    CHECK(westLitByEast.diffuseFactor < 0.75f, "west-facing bevel shadows under east light");
    CHECK(eastLitByEast.diffuseFactor > westLitByEast.diffuseFactor + 0.5f,
          "east vs west relief asymmetry is crisp");

    // Light orbits to the West (-X): relief reverses symmetrically!
    const Vec4 lightWest = { -0.8f, 0.0f, 0.6f, 0.85f };
    const MaterialShadeResult eastLitByWest =
        EvaluateMaterialShading(albedo, nEast, matteE, overheadSun, lightWest, warmTorch);
    const MaterialShadeResult westLitByWest =
        EvaluateMaterialShading(albedo, nWest, matteE, overheadSun, lightWest, warmTorch);
    CHECK(fabsf(westLitByWest.diffuseFactor - eastLitByEast.diffuseFactor) < 1e-4f,
          "west bevel under west light mirrors east bevel under east light");
    CHECK(fabsf(eastLitByWest.diffuseFactor - westLitByEast.diffuseFactor) < 1e-4f,
          "east bevel under west light mirrors west bevel under east light");

    // Light to the North (-Y) vs South (+Y)
    const Vec4 lightNorth = { 0.0f, -0.8f, 0.6f, 0.85f };
    const Vec4 lightSouth = { 0.0f, 0.8f, 0.6f, 0.85f };
    const MaterialShadeResult northLitByNorth =
        EvaluateMaterialShading(albedo, nNorth, matteE, overheadSun, lightNorth, warmTorch);
    const MaterialShadeResult southLitByNorth =
        EvaluateMaterialShading(albedo, nSouth, matteE, overheadSun, lightNorth, warmTorch);
    const MaterialShadeResult southLitBySouth =
        EvaluateMaterialShading(albedo, nSouth, matteE, overheadSun, lightSouth, warmTorch);
    CHECK(northLitByNorth.diffuseFactor > southLitByNorth.diffuseFactor + 0.5f,
          "north vs south relief asymmetry under north light");
    CHECK(fabsf(southLitBySouth.diffuseFactor - northLitByNorth.diffuseFactor) < 1e-4f,
          "south bevel under south light mirrors north bevel under north light");
}

void TestRoughnessModulatedSpecular()
{
    const Vec3 albedo = { 0.5f, 0.5f, 0.5f };
    const Vec3 sunDir = { 0.0f, 0.0f, 1.0f };
    const Vec4 lightDir = { 0.4f, 0.0f, 0.9165151f, 0.85f };
    const Vec4 lightCol = { 1.0f, 0.85f, 0.60f, 1.2f };

    // Normal aligned right along the half-vector H = normalize(L + V) for peak plate-armor glint
    const Vec3 halfAlignedN = Normalize3({ 0.4f, 0.0f, 1.9165151f });
    const Vec3 offAngleN = Normalize3({ -0.6f, 0.5f, 0.6245f });

    const MaterialShadeResult matteRes = EvaluateMaterialShading(
        albedo, halfAlignedN, { 0.0f, 0.0f, 0.0f, 1.0f }, sunDir, lightDir, lightCol);
    const MaterialShadeResult glossyAligned = EvaluateMaterialShading(
        albedo, halfAlignedN, { 0.0f, 0.0f, 0.0f, 0.20f }, sunDir, lightDir, lightCol);
    const MaterialShadeResult glossyOffAngle = EvaluateMaterialShading(
        albedo, offAngleN, { 0.0f, 0.0f, 0.0f, 0.20f }, sunDir, lightDir, lightCol);

    CHECK(matteRes.specularRgb.x < 1e-6f, "matte roughness (_e.a=1.0) produces zero specular");
    CHECK(glossyAligned.specularRgb.x > 0.35f,
          "polished plate armor (_e.a=0.2) produces crisp specular highlight along half-vector");
    CHECK(glossyAligned.specularRgb.x > glossyOffAngle.specularRgb.x * 5.0f,
          "specular highlight is directionally selective across normal angle");
}

void TestSelectiveHdrEmissiveThreshold()
{
    const Vec3 albedo = { 0.35f, 0.32f, 0.30f };
    const Vec3 flatN = { 0.0f, 0.0f, 1.0f };
    const Vec3 sunDir = { -1.0f, -1.0f, 0.5f };
    const Vec4 noDom = { 0.0f, 0.0f, 1.0f, 0.0f };
    const Vec4 defCol = { 1.0f, 0.96f, 0.90f, 0.65f };

    // 1. BC3 compression dark noise floor (<= 0.015) must NOT bleed emissive glow
    const MaterialShadeResult noiseFloor = EvaluateMaterialShading(
        albedo, flatN, { 0.012f, 0.010f, 0.014f, 1.0f }, sunDir, noDom, defCol);
    CHECK(noiseFloor.emissiveRgb.x < 1e-6f && noiseFloor.emissiveRgb.y < 1e-6f &&
              noiseFloor.emissiveRgb.z < 1e-6f,
          "BC3 dark emissive noise <= 0.015 is cleanly gated to 0");

    // 2. Bright glowing rune / lantern (_e.rgb = (1.0, 0.55, 0.15)) must exceed Phase 1 Karis
    //    bloom threshold (1.15 linear) after sRGB->linear (pow 2.2) even in a dark dungeon (lm=0.35)
    const MaterialShadeResult lantern = EvaluateMaterialShading(
        albedo, flatN, { 1.0f, 0.55f, 0.15f, 1.0f }, sunDir, noDom, defCol);
    CHECK(lantern.emissiveRgb.x > 1.80f, "emissive rune produces HDR radiance > 1.8");
    const float linearR = powf(lantern.finalRgb.x, 2.2f);
    const float linearG = powf(lantern.finalRgb.y, 2.2f);
    const float linearB = powf(lantern.finalRgb.z, 2.2f);
    const float dungeonLm = 0.35f;
    const float litLuma =
        (0.2126f * linearR + 0.7152f * linearG + 0.0722f * linearB) * dungeonLm;
    CHECK(litLuma > 1.15f,
          "HDR emissive rune exceeds Karis bloom threshold (1.15) under dungeon ambient");

    // 3. Neighboring non-emissive albedo stays strictly below Karis bloom threshold even in daylight
    const MaterialShadeResult plainWall = EvaluateMaterialShading(
        albedo, flatN, { 0.0f, 0.0f, 0.0f, 1.0f }, sunDir, noDom, defCol);
    const float wallLuma =
        0.2126f * powf(plainWall.finalRgb.x, 2.2f) + 0.7152f * powf(plainWall.finalRgb.y, 2.2f) +
        0.0722f * powf(plainWall.finalRgb.z, 2.2f);
    CHECK(wallLuma < 0.25f && wallLuma < 1.15f,
          "non-emissive albedo stays cleanly below Karis bloom threshold (zero washout)");
}

void TestRenderCommandsMaterialContract()
{
    static_assert(RenderMaterial_None == 0u, "RenderMaterial_None must be 0");
    static_assert(
        (RenderMaterial_HasNormal & RenderMaterial_HasEmissive) == 0u,
        "material flag bits must be disjoint");
    static_assert(
        (RenderMaterial_NormalDXT5nm & (RenderMaterial_HasNormal | RenderMaterial_HasEmissive)) ==
            0u,
        "DXT5nm flag bit must be disjoint");
    static_assert(
        sizeof(DrawQuadCmd) > sizeof(texture_handle_t) * 3u,
        "DrawQuadCmd carries albedo, normal, and emissive texture handles");
    static_assert(
        sizeof(DrawLandTileCmd) > sizeof(texture_handle_t) * 3u,
        "DrawLandTileCmd carries albedo, normal, and emissive texture handles");
}

} // namespace

int main()
{
    TestDxt5nmPackUnpackAndNaNSafety();
    TestFlatNormalZeroSeamParity();
    TestOrbitingPointLightReliefAsymmetry();
    TestRoughnessModulatedSpecular();
    TestSelectiveHdrEmissiveThreshold();
    TestRenderCommandsMaterialContract();

    if (g_failures > 0)
    {
        fprintf(stderr, "hd_normal_pack_test FAILED (%d failure(s))\n", g_failures);
        return 1;
    }

    printf("hd_normal_pack_test PASSED (all 6 test suites verified)\n");
    return 0;
}
