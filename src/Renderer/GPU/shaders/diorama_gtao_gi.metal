// SPDX-License-Identifier: AGPL-3.0-or-later
// Offline-compiled Metal 3.0 Compute Shaders for Tier B Half-Res Ground-Truth
// Ambient Occlusion (GTAO) + 1-Bounce Screen-Space Global Illumination (SSGI):
//   1. gtao_ssgi_cs           (8x8) : metric-3D horizon GTAO + cosine-weighted 1-bounce SSGI
//   2. gtao_ssgi_bilateral_cs (8x8) : depth- & normal-aware 5x5 edge-preserving bilateral filter
//
// SDL_GPU Metal Compute Resource-Slot Contract (verified against SDL_gpu_metal.m):
//   gtao_ssgi_cs:
//     num_uniform_buffers = 1            -> [[buffer(0)]] AoGiUniforms
//     num_samplers = 3                   -> [[texture(0..2)]] + [[sampler(0..2)]]
//       0: gDepth (depth2d), 1: gWorldNormal (texture2d), 2: sceneColor (texture2d)
//     num_readwrite_storage_textures = 1 -> [[texture(3)]] outRawAoGi (texture2d write)
//   gtao_ssgi_bilateral_cs:
//     num_uniform_buffers = 1            -> [[buffer(0)]] AoGiBilateralUniforms
//     num_samplers = 3                   -> [[texture(0..2)]] + [[sampler(0..2)]]
//       0: inRawAoGi (texture2d), 1: gDepth (depth2d), 2: gWorldNormal (texture2d)
//     num_readwrite_storage_textures = 1 -> [[texture(3)]] outFilteredAoGi (texture2d write)

#include <metal_stdlib>
using namespace metal;

constant float kPi = 3.14159265359f;

struct AoGiUniforms
{
    float4x4 uInvViewProj;
    float4   uHalfSizeAndInv;  // xy = (halfW, halfH), zw = (1/halfW, 1/halfH)
    float4   uFullSizeAndInv;  // xy = (fullW, fullH), zw = (1/fullW, 1/fullH)
    float4   uParams;          // x = worldDepthRef, y = radiusPx, z = aoStrength, w = giStrength
    float4   uMisc;            // x = maxMetricDistPx, y = frameIndex, z = giRadianceCap, w = reserved
};

struct AoGiBilateralUniforms
{
    float4x4 uInvViewProj;
    float4   uHalfSizeAndInv;  // xy = (halfW, halfH), zw = (1/halfW, 1/halfH)
    float4   uSigmas;          // x = worldDepthRef, y = heightSigmaPx, z = spatialSigma, w = normalPower
    float4   uAxisAndPad;      // xy = separable blur direction (1,0) or (0,1), zw = reserved
};

// Interleaved Gradient Noise (Jimenez 2014): low-discrepancy 2D screen-space jitter
// that turns structured ray-march banding into fine high-frequency noise removed cleanly
// by the 5x5 bilateral denoiser.
static inline float interleaved_gradient_noise(float2 p)
{
    return fract(52.9829189f * fract(dot(p, float2(0.06711056f, 0.00583715f))));
}

static inline float3 reconstruct_world_pos(float4x4 invVP, float2 uv, float depth)
{
    const float4 clipPos = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f);
    const float4 worldH = invVP * clipPos;
    const float invW = (abs(worldH.w) > 1e-6f) ? (1.0f / worldH.w) : 1.0f;
    return worldH.xyz * invW;
}

// Exact metric 3D reconstruction from UO isometric orthographic G-Buffer coordinates:
//   wx = (tx - ty) * 22
//   wy = (tx + ty) * 22 - 4 * z
//   wz = (tx + ty) - worldDepthRef + 1.27 + 0.01 * z
// Recovers true vertical elevation H_px = 4*z (exact 0 across flat ground, +64 px up a wall)
// and un-sheared isometric ground plane (wx, wy + H_px, H_px).
static inline float3 to_metric_3d(float3 worldPos, float worldDepthRef)
{
    const float hPx = (worldPos.z * 22.0f - (worldPos.y - worldDepthRef * 22.0f) - 27.94f) * 0.9478673f;
    return float3(worldPos.x, worldPos.y + hPx, hPx);
}

static inline float3 decode_gbuffer_normal(float4 raw)
{
    const float3 n = raw.xyz * 2.0f - 1.0f;
    const float lenSq = dot(n, n);
    return (lenSq > 1e-8f) ? (n * rsqrt(lenSq)) : float3(0.0f, 0.0f, 1.0f);
}

static inline float3 sample_scene_linear_radiance(
    texture2d<float, access::sample> sceneColor, sampler sLinear, float2 uv, float radianceCap)
{
    const float3 raw = max(sceneColor.sample(sLinear, uv, level(0.0f)).rgb, float3(0.0f));
    const float peak = max(raw.r, max(raw.g, raw.b));
    if (peak <= 0.002f)
    {
        return float3(0.0f);
    }
    // sceneFb stores gamma^(1/2.2) encoded color in [0..1] plus linear HDR emissives > 1.12;
    // avoid raising HDR highlights to ^2.2 so half-res SSGI never strobes while panning.
    const float3 lin = pow(min(raw, float3(1.0f)), float3(2.2f)) + max(raw - float3(1.12f), float3(0.0f));
    return min(lin, float3(radianceCap));
}

kernel void gtao_ssgi_cs(
    uint2 gid [[thread_position_in_grid]],
    constant AoGiUniforms &u [[buffer(0)]],
    depth2d<float, access::sample> gDepth [[texture(0)]],
    sampler sNearest [[sampler(0)]],
    texture2d<float, access::sample> gWorldNormal [[texture(1)]],
    sampler sNorm [[sampler(1)]],
    texture2d<float, access::sample> sceneColor [[texture(2)]],
    sampler sLinear [[sampler(2)]],
    texture2d<float, access::write> outRawAoGi [[texture(3)]])
{
    const uint halfW = uint(u.uHalfSizeAndInv.x + 0.5f);
    const uint halfH = uint(u.uHalfSizeAndInv.y + 0.5f);
    if (gid.x >= halfW || gid.y >= halfH)
    {
        return;
    }

    const float2 uv = (float2(gid) + float2(0.5f)) * u.uHalfSizeAndInv.zw;
    const float centerDepth = clamp(gDepth.sample(sNearest, uv, level(0.0f)), 0.0f, 1.0f);
    if (centerDepth >= 0.9999f)
    {
        outRawAoGi.write(float4(0.0f, 0.0f, 0.0f, 1.0f), gid);
        return;
    }

    const float worldDepthRef = u.uParams.x;
    const float radiusPx = max(u.uParams.y, 16.0f);
    const float aoStrength = clamp(u.uParams.z, 0.0f, 2.0f);
    const float giStrength = clamp(u.uParams.w, 0.0f, 2.0f);
    const float maxMetricDist = max(u.uMisc.x, radiusPx * 1.35f);
    const float maxMetricDistSq = maxMetricDist * maxMetricDist;
    const float invMaxMetricDist = 1.0f / maxMetricDist;
    const float radianceCap = max(u.uMisc.z, 1.0f);

    // Precompute affine orthographic metric-3D basis once per pixel (replaces 24 inner-loop 4x4 matmuls).
    const float3 m000 = to_metric_3d(reconstruct_world_pos(u.uInvViewProj, float2(0.0f, 0.0f), 0.0f), worldDepthRef);
    const float3 mDx  = to_metric_3d(reconstruct_world_pos(u.uInvViewProj, float2(1.0f, 0.0f), 0.0f), worldDepthRef) - m000;
    const float3 mDy  = to_metric_3d(reconstruct_world_pos(u.uInvViewProj, float2(0.0f, 1.0f), 0.0f), worldDepthRef) - m000;
    const float3 mDd  = to_metric_3d(reconstruct_world_pos(u.uInvViewProj, float2(0.0f, 0.0f), 1.0f), worldDepthRef) - m000;

    const float3 centerMetric = m000 + mDx * uv.x + mDy * uv.y + mDd * centerDepth;
    const float3 rawN = decode_gbuffer_normal(gWorldNormal.sample(sNorm, uv, level(0.0f)));
    // Evaluate horizon angles against the true surface normal (never biased toward +Z) so
    // continuous roof slopes, cobblestone road transitions, and planar ground have zero self-AO!
    const float3 centerN = rawN;
    const float flatSurfaceMask = smoothstep(0.84f, 0.96f, centerN.z);

    // 4 rotated horizon slices x 2 opposite directions = 8 azimuthal rays, 3 steps each (24 taps total).
    // World-space IGN jitter keeps AO/GI rock-solid during SmoothCamera panning.
    const uint kSliceCount = 4u;
    const uint kStepCount = 3u;
    const float2 worldNoiseSeed = floor(centerMetric.xy * 0.5f);
    const float angleNoise = interleaved_gradient_noise(worldNoiseSeed) * (kPi / float(kSliceCount));
    const float stepNoise = interleaved_gradient_noise(worldNoiseSeed + float2(17.0f, 31.0f));
    const float2 invFullSize = u.uFullSizeAndInv.zw;

    float totalOcc = 0.0f;
    float3 totalGi = float3(0.0f);

    for (uint s = 0u; s < kSliceCount; ++s)
    {
        const float phi = angleNoise + (float(s) / float(kSliceCount)) * kPi;
        float cPhi = 1.0f;
        const float sPhi = sincos(phi, cPhi);
        const float2 dir2d = float2(cPhi, sPhi);

        for (int side = -1; side <= 1; side += 2)
        {
            const float2 rayUvDir = dir2d * float(side) * invFullSize;
            // Reject grazing horizon angles (< ~14 deg) so gentle road edges & continuous roofs
            // never generate dark smoky GTAO borders or row washboard bands.
            float maxSinH = 0.25f;

            for (uint k = 0u; k < kStepCount; ++k)
            {
                const float t = (float(k) + 0.30f + 0.55f * stepNoise) / float(kStepCount);
                const float stepPx = 3.0f + radiusPx * (t * t);
                const float2 tapUv = uv + rayUvDir * stepPx;
                if (tapUv.x < 0.002f || tapUv.x > 0.998f || tapUv.y < 0.002f || tapUv.y > 0.998f)
                {
                    break;
                }

                const float tapDepth = clamp(gDepth.sample(sNearest, tapUv, level(0.0f)), 0.0f, 1.0f);
                if (tapDepth >= 0.9999f)
                {
                    continue;
                }

                const float3 tapMetric = m000 + mDx * tapUv.x + mDy * tapUv.y + mDd * tapDepth;
                const float3 delta = tapMetric - centerMetric;
                const float distSq = dot(delta, delta);
                if (distSq < 4.0f || distSq > maxMetricDistSq)
                {
                    continue;
                }

                const float invDist = rsqrt(distSq);
                const float dist = distSq * invDist;
                const float3 rayDir = delta * invDist;
                const float sinH = clamp(dot(rayDir, centerN), 0.0f, 0.995f);

                // On flat ground/roads/roofs, require genuine geometric elevation relief (>= 4..13px)
                // so subtle curbs & smooth roof rows produce zero smoky halo while wall bases &
                // doorways receive crisp grounded crevice AO.
                const float absDeltaH = abs(delta.z);
                const float stepRelief = mix(1.0f, smoothstep(4.0f, 13.0f, absDeltaH), flatSurfaceMask);

                // Tight quadratic falloff + thickness rejection suppresses halo ghosting along
                // elevated roof eaves and cliff silhouettes.
                const float invRatio = clamp(1.0f - dist * invMaxMetricDist, 0.0f, 1.0f);
                const float falloff = invRatio * invRatio;
                const float thicknessFade =
                    1.0f - smoothstep(maxMetricDist * 0.55f, maxMetricDist * 0.92f, absDeltaH);
                const float effectiveSinH = sinH * (0.30f + 0.70f * falloff) * stepRelief * thicknessFade;

                if (effectiveSinH > maxSinH)
                {
                    const float deltaHorizon = effectiveSinH - maxSinH;
                    totalOcc += deltaHorizon * falloff;

                    // 1-Bounce Diffuse SSGI: integrate visible solid-angle slice luminance
                    // from the newly discovered occluder surface (lit walls, roofs, grass, torches).
                    if (giStrength > 1e-4f)
                    {
                        const float3 tapN = decode_gbuffer_normal(
                            gWorldNormal.sample(sNorm, tapUv, level(0.0f)));
                        const float facing = clamp(dot(tapN, -rayDir) * 0.65f + 0.35f, 0.15f, 1.0f);
                        const float3 tapRad =
                            sample_scene_linear_radiance(sceneColor, sLinear, tapUv, radianceCap);
                        const float bounceWeight = deltaHorizon * falloff * facing;
                        totalGi += tapRad * bounceWeight;
                    }

                    maxSinH = effectiveSinH;
                }
            }
        }
    }

    const float invRayCount = 1.0f / float(kSliceCount * 2u);
    const float avgOcc = clamp(totalOcc * invRayCount * aoStrength, 0.0f, 0.48f);
    const float visibility = clamp(1.0f - avgOcc, 0.52f, 1.0f);
    const float3 indirectGi = max(totalGi * (invRayCount * giStrength), float3(0.0f));

    outRawAoGi.write(float4(indirectGi, visibility), gid);
}

kernel void gtao_ssgi_bilateral_cs(
    uint2 gid [[thread_position_in_grid]],
    constant AoGiBilateralUniforms &u [[buffer(0)]],
    texture2d<float, access::sample> inRawAoGi [[texture(0)]],
    sampler sNearest [[sampler(0)]],
    depth2d<float, access::sample> gDepth [[texture(1)]],
    sampler sDepth [[sampler(1)]],
    texture2d<float, access::sample> gWorldNormal [[texture(2)]],
    sampler sNorm [[sampler(2)]],
    texture2d<float, access::write> outFilteredAoGi [[texture(3)]])
{
    const uint halfW = uint(u.uHalfSizeAndInv.x + 0.5f);
    const uint halfH = uint(u.uHalfSizeAndInv.y + 0.5f);
    if (gid.x >= halfW || gid.y >= halfH)
    {
        return;
    }

    const float2 invHalf = u.uHalfSizeAndInv.zw;
    const float2 uv = (float2(gid) + float2(0.5f)) * invHalf;
    const float centerDepth = clamp(gDepth.sample(sDepth, uv, level(0.0f)), 0.0f, 1.0f);
    if (centerDepth >= 0.9999f)
    {
        outFilteredAoGi.write(float4(0.0f, 0.0f, 0.0f, 1.0f), gid);
        return;
    }

    const float worldDepthRef = u.uSigmas.x;
    const float heightSigma = max(u.uSigmas.y, 1.0f);
    const float spatialSigma = max(u.uSigmas.z, 0.5f);
    const float normalPower = max(u.uSigmas.w, 1.0f);
    const float inv2Height2 = 1.0f / (2.0f * heightSigma * heightSigma);
    const float inv2Spatial2 = 1.0f / (2.0f * spatialSigma * spatialSigma);
    const bool fastPow4 = (abs(normalPower - 4.0f) < 0.05f);

    // Precompute affine orthographic height basis once per thread (zero inner-loop mat4 muls).
    const float3 p000 = reconstruct_world_pos(u.uInvViewProj, float2(0.0f, 0.0f), 0.0f);
    const float3 p100 = reconstruct_world_pos(u.uInvViewProj, float2(1.0f, 0.0f), 0.0f);
    const float3 p010 = reconstruct_world_pos(u.uInvViewProj, float2(0.0f, 1.0f), 0.0f);
    const float3 p001 = reconstruct_world_pos(u.uInvViewProj, float2(0.0f, 0.0f), 1.0f);
    const float h000 = to_metric_3d(p000, worldDepthRef).z;
    const float hDx  = to_metric_3d(p100, worldDepthRef).z - h000;
    const float hDy  = to_metric_3d(p010, worldDepthRef).z - h000;
    const float hDd  = to_metric_3d(p001, worldDepthRef).z - h000;

    const float centerH = h000 + hDx * uv.x + hDy * uv.y + hDd * centerDepth;
    const float3 centerN = decode_gbuffer_normal(gWorldNormal.sample(sNorm, uv, level(0.0f)));
    const float2 stepUv = u.uAxisAndPad.xy * invHalf;

    // Include center sample directly (weight = 1.0, skips redundant center depth/normal refetch).
    float4 accum = inRawAoGi.sample(sNearest, uv, level(0.0f));
    float wSum = 1.0f;

    // Separable 5-tap edge-preserving 1D bilateral filter (2.5x fewer fetches than 5x5 2D while
    // keeping razor-sharp elevation & normal lock along wall bases and roof eaves).
    for (int k = -2; k <= 2; ++k)
    {
        if (k == 0)
        {
            continue;
        }
        const float2 tapUv = clamp(uv + stepUv * float(k), float2(0.001f), float2(0.999f));
        const float tapDepth = clamp(gDepth.sample(sDepth, tapUv, level(0.0f)), 0.0f, 1.0f);
        if (tapDepth >= 0.9999f)
        {
            continue;
        }

        const float tapH = h000 + hDx * tapUv.x + hDy * tapUv.y + hDd * tapDepth;
        const float3 tapN = decode_gbuffer_normal(gWorldNormal.sample(sNorm, tapUv, level(0.0f)));

        const float dH = tapH - centerH;
        const float dSpatial2 = float(k * k);
        const float wSpatial = exp(-dSpatial2 * inv2Spatial2);
        const float wHeight = exp(-(dH * dH) * inv2Height2);
        const float nd = max(dot(centerN, tapN), 0.0f);
        const float nd2 = nd * nd;
        const float wNormal = fastPow4 ? (nd2 * nd2) : pow(nd, normalPower);
        const float w = wSpatial * wHeight * (0.12f + 0.88f * wNormal);

        const float4 sVal = inRawAoGi.sample(sNearest, tapUv, level(0.0f));
        accum += sVal * w;
        wSum += w;
    }

    const float4 result = (wSum > 1e-5f) ? (accum / wSum) : float4(0.0f, 0.0f, 0.0f, 1.0f);
    outFilteredAoGi.write(float4(max(result.rgb, float3(0.0f)), clamp(result.a, 0.52f, 1.0f)), gid);
}
