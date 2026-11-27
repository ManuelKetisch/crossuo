// SPDX-License-Identifier: AGPL-3.0-or-later
// Offline-compiled Metal 3.0 Shadow Depth Shaders for Tier B Diorama
// (MOD-041 / ADR-006):
//   1. Orthographic Sun Shadow Map (vs_diorama_sun_shadow / fs_diorama_shadow_depth)
//   2. Dual-Paraboloid Local Torch Shadow Atlas (vs_diorama_torch_shadow / fs_diorama_torch_shadow)
//
// SDL_GPU Metal Resource-Slot Contract (verified against SDL_gpu_metal.m):
//   Vertex stage:
//     [[stage_in]]  : DioramaWorldVertex (64 B stride; attr 0=pos, attr 7=materialFlags)
//     [[buffer(0)]] : Uniform block (SDL_PushGPUVertexUniformData slot 0)
//   Fragment stage:
//     No uniform buffers, samplers, or color outputs (depth-only D32_FLOAT pass;
//     SDL_CreateGPUGraphicsPipeline requires a non-null fragment function).

#include <metal_stdlib>
using namespace metal;

constant uint kDioramaFlag_CastsShadow = 1u << 4;

struct ShadowVSIn
{
    float3 inPos           [[attribute(0)]];
    uint   inMaterialFlags [[attribute(7)]];
};

struct DioramaSunShadowUniforms
{
    float4x4 uLightViewProj;
    float4   uDepthParams; // x = worldDepthRef, y = normalBiasPx, z = reserved, w = reserved
};

struct DioramaTorchShadowUniforms
{
    float4 uLightPosAndRadius; // xyz = torch worldPos (shifted by worldDepthRef), w = radius
    float4 uDepthAndHemi;      // x = worldDepthRef, y = hemisphereSign (+1 or -1), z = nearClip, w = reserved
};

struct SunShadowVSOut
{
    float4 position [[position]];
};

struct TorchShadowVSOut
{
    float4 position [[position]];
    float  hemiZ;
};

vertex SunShadowVSOut vs_diorama_sun_shadow(
    ShadowVSIn in [[stage_in]],
    constant DioramaSunShadowUniforms &u [[buffer(0)]])
{
    SunShadowVSOut out;
    if ((in.inMaterialFlags & kDioramaFlag_CastsShadow) == 0u)
    {
        // Cull non-shadow-casting geometry cleanly outside clip volume.
        out.position = float4(2.0f, 2.0f, 2.0f, 1.0f);
        return out;
    }

    const float3 worldPos = float3(in.inPos.x, in.inPos.y, in.inPos.z - u.uDepthParams.x);
    out.position = u.uLightViewProj * float4(worldPos, 1.0f);
    return out;
}

fragment void fs_diorama_shadow_depth()
{
    // Depth-only pass; hardware writes rasterized D32_FLOAT depth.
}

vertex TorchShadowVSOut vs_diorama_torch_shadow(
    ShadowVSIn in [[stage_in]],
    constant DioramaTorchShadowUniforms &u [[buffer(0)]])
{
    TorchShadowVSOut out;
    if ((in.inMaterialFlags & kDioramaFlag_CastsShadow) == 0u)
    {
        out.position = float4(2.0f, 2.0f, 2.0f, 1.0f);
        out.hemiZ = -1.0f;
        return out;
    }

    const float3 worldPos = float3(in.inPos.x, in.inPos.y, in.inPos.z - u.uDepthAndHemi.x);
    const float3 rel = worldPos - u.uLightPosAndRadius.xyz;
    const float radius = max(u.uLightPosAndRadius.w, 1.0f);
    const float dist = length(rel);

    if (dist < 1e-4f)
    {
        out.position = float4(0.0f, 0.0f, 0.0f, 1.0f);
        out.hemiZ = 1.0f;
        return out;
    }

    const float3 dir = rel / dist;
    const float hemiSign = (u.uDepthAndHemi.y >= 0.0f) ? 1.0f : -1.0f;
    const float hemiZ = dir.z * hemiSign;

    // Dual-paraboloid projection: maps hemisphere onto unit disc in NDC [-1, 1]^2.
    // Emit unclamped dist / radius so hardware far-plane depth clipping cleanly clips
    // triangles straddling dist == radius without distorting interpolated depth.
    const float denom = max(1.0f + hemiZ, 0.05f);
    const float2 parabNdc = dir.xy / denom;
    const float linearDepth = dist / radius;

    out.position = float4(parabNdc.x, parabNdc.y, linearDepth, 1.0f);
    out.hemiZ = hemiZ;
    return out;
}

fragment void fs_diorama_torch_shadow(TorchShadowVSOut in [[stage_in]])
{
    // Small overlap past the equator prevents cracks between +Z and -Z hemispheres.
    if (in.hemiZ < -0.05f)
    {
        discard_fragment();
    }
}
