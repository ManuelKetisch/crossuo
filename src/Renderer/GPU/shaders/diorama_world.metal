// SPDX-License-Identifier: AGPL-3.0-or-later
// Offline-compiled Metal 3.0 4-MRT PBR G-Buffer Geometry Pass for Tier B Diorama
// World Builder (MOD-040 / ADR-006).
//
// SDL_GPU Metal Resource-Slot Contract (matches hd2d_world.metal & motion_vectors.metal):
//   Vertex stage:
//     [[buffer(0)]]  : DioramaWorldVertexUniforms (SDL_PushGPUVertexUniformData slot 0)
//     [[stage_in]]   : DioramaWorldVertex attributes (64 B packed, VB slot 0)
//   Fragment stage:
//     [[buffer(0)]]  : DioramaWorldFragmentUniforms (SDL_PushGPUFragmentUniformData slot 0)
//     [[color(0)]]   : Albedo      (R8G8B8A8_UNORM)
//     [[color(1)]]   : WorldNormal (R10G10B10A2_UNORM; xyz=encoded normal [0..1], a=shadingClass/3)
//     [[color(2)]]   : ORM         (R8G8B8A8_UNORM; R=AO, G=Roughness, B=Metallic, A=Wetness)
//     [[color(3)]]   : Emissive    (R16G16B16A16_FLOAT; linear HDR emissive radiance)

#include <metal_stdlib>
using namespace metal;

constant uint kDioramaFlag_Water    = 1u << 2;
constant uint kDioramaFlag_Foliage  = 1u << 3;
constant uint kDioramaFlag_Emissive = 1u << 8;

struct DioramaVSIn
{
    float3 inPos           [[attribute(0)]];
    float3 inNormal        [[attribute(1)]];
    float2 inUV            [[attribute(2)]];
    float4 inAlbedo        [[attribute(3)]];
    float4 inOrm           [[attribute(4)]];
    float4 inEmissive      [[attribute(5)]];
    float  inWorldZ        [[attribute(6)]];
    uint   inMaterialFlags [[attribute(7)]];
};

struct DioramaVSOut
{
    float4 position      [[position]];
    float3 worldNormal;
    float2 uv;
    float4 albedo;
    float4 orm;
    float4 emissive;
    float  worldZ;
    float2 worldXY;
    uint   materialFlags [[flat]];
};

struct DioramaWorldVertexUniforms
{
    float4x4 uViewProj;
    float4   uDepthAndTime;    // x = worldDepthRef, y = timeSeconds, z = nearZ, w = farZ
    float4   uCutawayAndFlags; // x = maxDrawZ, y = noDrawRoof, z = reserved, w = reserved
};

struct DioramaWorldFragmentUniforms
{
    float4 uTimeAndTuning; // x = timeSeconds, y = emissiveScale, z = detailStrength, w = reserved
};

struct DioramaGBufferOut
{
    float4 albedo      [[color(0)]];
    float4 worldNormal [[color(1)]];
    float4 orm         [[color(2)]];
    float4 emissive    [[color(3)]];
};

static inline float sanitize_unit(float x)
{
    float clean = (isnan(x) || isinf(x)) ? 0.0f : x;
    return clamp(clean, 0.0f, 1.0f);
}

static inline float3 sanitize_hdr3(float3 v, float maxVal)
{
    return float3(
        (isnan(v.x) || isinf(v.x)) ? 0.0f : clamp(v.x, 0.0f, maxVal),
        (isnan(v.y) || isinf(v.y)) ? 0.0f : clamp(v.y, 0.0f, maxVal),
        (isnan(v.z) || isinf(v.z)) ? 0.0f : clamp(v.z, 0.0f, maxVal));
}

vertex DioramaVSOut vs_diorama_world(
    DioramaVSIn in [[stage_in]],
    constant DioramaWorldVertexUniforms &u [[buffer(0)]])
{
    DioramaVSOut out;
    // Shift camera-independent isometric depth key by -worldDepthRef so visible
    // tiles project cleanly inside orthographic [-1024, 1024] -> ZO depth [0, 1].
    float3 viewSpacePos = float3(in.inPos.x, in.inPos.y, in.inPos.z - u.uDepthAndTime.x);
    out.position = u.uViewProj * float4(viewSpacePos, 1.0f);
    out.worldNormal = in.inNormal;
    out.uv = in.inUV;
    out.albedo = in.inAlbedo;
    out.orm = in.inOrm;
    out.emissive = in.inEmissive;
    out.worldZ = in.inWorldZ;
    out.worldXY = in.inPos.xy;
    out.materialFlags = in.inMaterialFlags;
    return out;
}

fragment DioramaGBufferOut fs_diorama_world(
    DioramaVSOut in [[stage_in]],
    constant DioramaWorldFragmentUniforms &u [[buffer(0)]])
{
    DioramaGBufferOut out;

    const float timeSec = u.uTimeAndTuning.x;
    const float emisScale = (u.uTimeAndTuning.y > 0.01f) ? u.uTimeAndTuning.y : 1.0f;
    const float detailAmt = sanitize_unit(u.uTimeAndTuning.z);

    float3 n = in.worldNormal;
    const float nLen = length(n);
    n = (nLen > 1e-5f) ? (n / nLen) : float3(0.0f, 0.0f, 1.0f);

    float3 albedoRgb = in.albedo.rgb;
    float ao = sanitize_unit(in.orm.r);
    float roughness = clamp(sanitize_unit(in.orm.g), 0.04f, 1.0f);
    float metallic = sanitize_unit(in.orm.b);
    float wetness = sanitize_unit(in.orm.a);
    float3 emissiveRgb = in.emissive.rgb;

    // Subtle procedural micro-detail so flat diorama tiles carry rich PBR normal/roughness
    // variation for MOD-041 deferred lighting without aliasing under orthographic panning.
    if ((in.materialFlags & kDioramaFlag_Water) != 0u)
    {
        float p1 = in.worldXY.x * 0.07f + in.worldXY.y * 0.05f - timeSec * 1.6f;
        float p2 = in.worldXY.x * -0.05f + in.worldXY.y * 0.08f + timeSec * 1.2f;
        float2 ripple = float2(cos(p1) * 0.06f, cos(p2) * 0.06f) * detailAmt;
        n = normalize(n + float3(ripple.x, ripple.y, 0.0f));
        wetness = 1.0f;
    }
    else if ((in.materialFlags & kDioramaFlag_Foliage) != 0u)
    {
        float leafVar = sin(in.uv.x * 12.566f) * sin(in.uv.y * 12.566f) * 0.04f * detailAmt;
        albedoRgb = clamp(albedoRgb + float3(leafVar * 0.5f, leafVar, leafVar * 0.3f), 0.0f, 1.0f);
    }
    else
    {
        float grain = sin(in.worldXY.x * 0.14f) * cos(in.worldXY.y * 0.14f) * 0.025f * detailAmt;
        albedoRgb = clamp(albedoRgb + float3(grain), 0.0f, 1.0f);
        roughness = clamp(roughness - grain * 0.5f, 0.06f, 1.0f);
    }

    if ((in.materialFlags & kDioramaFlag_Emissive) != 0u)
    {
        float flicker = 0.90f + 0.10f * sin(timeSec * 6.5f + in.worldXY.x * 0.09f + in.worldXY.y * 0.07f);
        emissiveRgb *= (flicker * emisScale);
    }

    const float shadingClassNorm = clamp(in.emissive.a / 3.0f, 0.0f, 1.0f);
    const float3 encodedNormal = clamp(n * 0.5f + 0.5f, 0.0f, 1.0f);

    out.albedo = float4(clamp(albedoRgb, 0.0f, 1.0f), sanitize_unit(in.albedo.a));
    out.worldNormal = float4(encodedNormal, shadingClassNorm);
    out.orm = float4(ao, roughness, metallic, wetness);
    out.emissive = float4(sanitize_hdr3(emissiveRgb, 32.0f), 1.0f);
    return out;
}
