// SPDX-License-Identifier: AGPL-3.0-or-later
// Offline-compiled Metal 3.0 Compute Shaders for Tier B Orthographic Froxel
// Volumetric Dungeon Fog & God-Rays (MOD-041 / ADR-006):
//   1. froxel_inject_cs             (8x8x4) : density + sun god-rays + point lights + temporal blend
//   2. froxel_accumulate_cs         (8x8x1) : front-to-back linear-Z ray-march accumulation
//   3. froxel_bilateral_upsample_cs (8x8x1) : half-res depth-aware bilateral upsample
//
// SDL_GPU Metal Compute Resource-Slot Contract (verified against SDL_gpu_metal.m):
//   froxel_inject_cs:
//     num_uniform_buffers = 1              -> [[buffer(0)]] FroxelInjectUniforms
//     num_readonly_storage_buffers = 1     -> [[buffer(1)]] DioramaPointLight[]
//     num_samplers = 3                     -> [[texture(0..2)]] + [[sampler(0..2)]]
//       0: sunShadowMap (depth2d), 1: prevFroxelHistory (texture3d), 2: motionVectors (texture2d)
//     num_readwrite_storage_textures = 1   -> [[texture(3)]] outCurrFroxel (texture3d write)
//   froxel_accumulate_cs:
//     num_uniform_buffers = 1              -> [[buffer(0)]] FroxelAccumulateUniforms
//     num_readonly_storage_textures = 1    -> [[texture(0)]] inFroxelVolume (texture3d read)
//     num_readwrite_storage_textures = 1   -> [[texture(1)]] outAccumVolume (texture3d write)
//   froxel_bilateral_upsample_cs:
//     num_uniform_buffers = 1              -> [[buffer(0)]] FroxelBilateralUniforms
//     num_samplers = 2                     -> [[texture(0..1)]] + [[sampler(0..1)]]
//       0: accumVolume (texture3d), 1: gbufferDepth (depth2d)
//     num_readwrite_storage_textures = 1   -> [[texture(2)]] outHalfResFog (texture2d write)

#include <metal_stdlib>
using namespace metal;

constant float kPi = 3.14159265359f;

struct DioramaPointLightGpu
{
    float4 posAndRadius;     // xyz = metric-3D worldPos (wx, wy + H_px, H_px), w = radius
    float4 colorAndIntensity; // rgb = linear color, w = intensity
};

struct FroxelInjectUniforms
{
    float4x4 uInvViewProj;
    float4x4 uSunLightViewProj;
    float4   uGridDims;        // x = W, y = H, z = D, w = sliceThicknessPx
    float4   uSunDirAndBias;   // xyz = unit sun dir (toward sun), w = sunDepthBias
    float4   uSunColorAndInt;  // rgb = sun color, w = sun intensity
    float4   uFogAlbedoAndG;   // rgb = fog albedo, w = Henyey-Greenstein g
    float4   uDensityParams;   // x = baseDensity, y = heightDensity, z = heightBaseZ, w = heightFalloff
    float4   uTemporalAndMisc; // x = temporalWeight (0 on ADR-006 §3 #2 reset), y = lightCount, z = timeSec, w = ambientInt
    float4   uOrthoZAndFlags;  // x = nearZ (-1024), y = farZ (1024), z = sunShadowValid, w = dungeonMode
    float4   uMetricAndReproj; // x = worldDepthRef, y = deltaDepth01, z = camMotionU, w = camMotionV
};

struct FroxelAccumulateUniforms
{
    float4 uGridDims;    // x = W, y = H, z = D, w = sliceThicknessPx
    float4 uNearFarMisc; // x = nearZ, y = farZ, z = reserved, w = reserved
};

struct FroxelBilateralUniforms
{
    float4 uHalfSizeAndInv; // xy = (halfW, halfH), zw = (1/halfW, 1/halfH)
    float4 uFullSizeAndInv; // xy = (fullW, fullH), zw = (1/fullW, 1/fullH)
    float4 uGridAndSigmas;  // x = gridD, y = depthSigma, z = spatialSigma, w = reserved
};

static inline float henyey_greenstein(float cosTheta, float g)
{
    const float gc = clamp(g, -0.95f, 0.95f);
    const float g2 = gc * gc;
    const float denom = max(1.0f + g2 - 2.0f * gc * cosTheta, 1e-4f);
    return (1.0f - g2) / (4.0f * kPi * denom * sqrt(denom));
}

static inline float hash_jitter_spatial(uint3 gid)
{
    const float n = sin(float(gid.x) * 12.9898f + float(gid.y) * 78.233f + float(gid.z) * 37.719f);
    return fract(n * 43758.5453f) - 0.5f;
}

// Exact metric 3D reconstruction from UO isometric orthographic coordinates:
//   wx = (tx - ty) * 22
//   wy = (tx + ty) * 22 - 4 * z
//   wz = (tx + ty) - worldDepthRef + 1.27 + 0.01 * z
// Recovers true vertical elevation H_px = 4*z (invariant to worldDepthRef tile steps)
// and un-sheared isometric ground plane (wx, wy + H_px, H_px) matching ShadowMapPass.
static inline float3 to_metric_3d(float3 worldPos, float worldDepthRef)
{
    const float hPx =
        (worldPos.z * 22.0f - (worldPos.y - worldDepthRef * 22.0f) - 27.94f) * 0.9478673f;
    return float3(worldPos.x, worldPos.y + hPx, hPx);
}

static inline float sample_sun_shadow_froxel(
    depth2d<float, access::sample> sunShadowMap,
    sampler sShadow,
    float4x4 sunVP,
    float3 metricPos,
    float bias)
{
    const float4 clip = sunVP * float4(metricPos, 1.0f);
    const float invW = (abs(clip.w) > 1e-6f) ? (1.0f / clip.w) : 1.0f;
    const float3 ndc = clip.xyz * invW;
    const float2 uv = float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f);
    if (uv.x < 0.0f || uv.x > 1.0f || uv.y < 0.0f || uv.y > 1.0f || ndc.z < 0.0f || ndc.z > 1.0f)
    {
        return 1.0f;
    }
    const float mapDepth = sunShadowMap.sample(sShadow, uv, level(0.0f));
    return ((ndc.z - bias) <= mapDepth) ? 1.0f : 0.0f;
}

kernel void froxel_inject_cs(
    uint3 gid [[thread_position_in_grid]],
    constant FroxelInjectUniforms &u [[buffer(0)]],
    device const DioramaPointLightGpu *lights [[buffer(1)]],
    depth2d<float, access::sample> sunShadowMap [[texture(0)]],
    sampler sShadow [[sampler(0)]],
    texture3d<float, access::sample> prevFroxelHistory [[texture(1)]],
    sampler sLinear3D [[sampler(1)]],
    texture2d<float, access::sample> motionVectorsTex [[texture(2)]],
    sampler sLinear2D [[sampler(2)]],
    texture3d<float, access::write> outCurrFroxel [[texture(3)]])
{
    (void)motionVectorsTex;
    (void)sLinear2D;

    const uint gridW = uint(u.uGridDims.x + 0.5f);
    const uint gridH = uint(u.uGridDims.y + 0.5f);
    const uint gridD = uint(u.uGridDims.z + 0.5f);
    if (gid.x >= gridW || gid.y >= gridH || gid.z >= gridD)
    {
        return;
    }

    const float temporalWeight = clamp(u.uTemporalAndMisc.x, 0.0f, 0.95f);
    const float2 camMotionUV = u.uMetricAndReproj.zw;
    const float panCells = length(camMotionUV * float2(float(gridW), float(gridH)));
    // Use temporally stable spatial dither (no per-frame time strobing) and damp smoothly
    // while panning/running so volumetric fog never flickers across coarse depth slices.
    const float panStability = clamp(1.0f - panCells * 1.5f, 0.0f, 1.0f);
    const float zJitter = (temporalWeight > 0.01f)
        ? (hash_jitter_spatial(gid) * 0.25f * panStability)
        : 0.0f;

    const float2 uv = (float2(gid.xy) + float2(0.5f)) / float2(float(gridW), float(gridH));
    // Strictly linear orthographic Z distribution over UO [-1024, 1024] -> ZO depth [0, 1].
    const float depth01 = clamp((float(gid.z) + 0.5f + zJitter) / float(gridD), 0.0f, 1.0f);

    const float4 clipPos = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth01, 1.0f);
    const float4 worldH = u.uInvViewProj * clipPos;
    const float invW = (abs(worldH.w) > 1e-6f) ? (1.0f / worldH.w) : 1.0f;
    const float3 worldPos = worldH.xyz * invW;
    const float3 metricPos = to_metric_3d(worldPos, u.uMetricAndReproj.x);

    // Early-out empty sky/underground slices far outside the atmospheric slab [-900, +2200]
    // (one full slice margin ~700 px ensures previous-frame temporal history is also strictly 0).
    if (metricPos.z <= -1600.0f || metricPos.z >= 2900.0f)
    {
        outCurrFroxel.write(float4(0.0f), gid);
        return;
    }

    // Height-modulated dungeon / atmospheric fog density evaluated in true metric-3D elevation
    // (100% invariant to worldDepthRef tile steps when walking/running!). Each orthographic
    // slice spans ~667 px of metricPos.z, so keep the atmospheric slab smoothly spanning
    // ~3-4 slices around the ground plane while zeroing out the empty sky void above +2200 px.
    const float baseDensity = max(u.uDensityParams.x, 0.0f);
    const float heightDensity = max(u.uDensityParams.y, 0.0f);
    const float heightDelta = max(metricPos.z - u.uDensityParams.z, 0.0f) * 0.04795f;
    const float heightFactor = exp(-heightDelta * max(u.uDensityParams.w, 0.0f));
    const float dungeonBoost = (u.uOrthoZAndFlags.w > 0.5f) ? 1.45f : 1.0f;
    const float slabMask = (1.0f - smoothstep(900.0f, 2200.0f, metricPos.z)) *
                           smoothstep(-900.0f, -150.0f, metricPos.z);
    const float extinction = clamp(
        (baseDensity + heightDensity * heightFactor) * dungeonBoost * slabMask, 0.0f, 0.25f);

    float4 currVal = float4(0.0f);
    if (extinction > 1e-6f)
    {
        // Orthographic camera view direction points along +Z toward the eye;
        // light propagation direction is -dirToLight, so forward scattering cosTheta = -dirToLight.z.
        const float sunDirLenSq = dot(u.uSunDirAndBias.xyz, u.uSunDirAndBias.xyz);
        const float3 sunDir = (sunDirLenSq > 1e-10f)
            ? (u.uSunDirAndBias.xyz * rsqrt(sunDirLenSq))
            : float3(0.0f, 0.0f, 1.0f);

        float sunVis = 1.0f;
        if (u.uOrthoZAndFlags.z > 0.5f)
        {
            sunVis = sample_sun_shadow_froxel(
                sunShadowMap, sShadow, u.uSunLightViewProj, metricPos, u.uSunDirAndBias.w);
        }

        // Physical forward-scattering phase (-sunDir.z) blended with subtle
        // isotropic multiple-scattering lobe so overhead isometric sun shafts remain readable.
        const float sunPhase = mix(
            henyey_greenstein(-sunDir.z, u.uFogAlbedoAndG.w),
            1.0f / (4.0f * kPi),
            0.35f);
        float3 inScattering = u.uSunColorAndInt.rgb * (u.uSunColorAndInt.w * sunVis * sunPhase);

        // Ambient volumetric base glow so dark dungeon corridors retain subtle depth cues.
        inScattering += u.uFogAlbedoAndG.rgb * max(u.uTemporalAndMisc.w, 0.0f);

        // Local torch & MOD-042 spell VFX volumetric point-light scattering in true metric-3D space.
        const uint lightCount = min(uint(u.uTemporalAndMisc.y + 0.5f), 128u);
        const float gPoint = clamp(u.uFogAlbedoAndG.w * 0.65f, -0.95f, 0.95f);
        const float gPoint2 = gPoint * gPoint;
        const float gPointBase = 1.0f + gPoint2;
        const float gPointTwoG = 2.0f * gPoint;
        const float gPointNum = (1.0f - gPoint2) / (4.0f * kPi);

        for (uint i = 0u; i < lightCount; ++i)
        {
            const DioramaPointLightGpu l = lights[i];
            const float radius = l.posAndRadius.w;
            const float intensity = l.colorAndIntensity.w;
            if (radius <= 1e-3f || intensity <= 1e-4f)
            {
                continue;
            }
            const float3 toLight = l.posAndRadius.xyz - metricPos;
            const float distSq = dot(toLight, toLight);
            const float radiusSq = radius * radius;
            if (distSq >= radiusSq)
            {
                continue;
            }
            const float invDist = rsqrt(max(distSq, 1e-4f));
            const float dist = distSq * invDist;
            const float ratio = dist / radius;
            const float ratio2 = ratio * ratio;
            const float window = max(1.0f - ratio2 * ratio2, 0.0f);
            const float atten = (window * window) / (distSq * 0.0025f + 1.0f);
            // Physical forward scattering toward eye: cosTheta = -lDir.z.
            const float cosTheta = -toLight.z * invDist;
            const float denom = max(gPointBase - gPointTwoG * cosTheta, 1e-4f);
            const float phase = gPointNum / (denom * sqrt(denom));
            inScattering += l.colorAndIntensity.rgb * (intensity * atten * phase);
        }

        // Multiply by fog albedo and local scattering coefficient.
        const float3 scattered = max(inScattering * u.uFogAlbedoAndG.rgb * extinction, float3(0.0f));
        currVal = float4(scattered, extinction);
    }

    // Exact 3D orthographic temporal reprojection (ADR-006 §3 #2: skipped cleanly when temporalWeight == 0).
    // Uses uniform camera pan velocity + worldDepthRef Z-shift compensation so moving mobile sprites
    // never smear volumetric rays and player tile steps never pop history depth slices.
    if (temporalWeight > 0.0f)
    {
        const float2 prevUV = uv - camMotionUV;
        const float prevW = (float(gid.z) + 0.5f) / float(gridD) - u.uMetricAndReproj.y;
        if (prevUV.x >= 0.0f && prevUV.x <= 1.0f &&
            prevUV.y >= 0.0f && prevUV.y <= 1.0f &&
            prevW >= 0.0f && prevW <= 1.0f)
        {
            const float4 prevVal = prevFroxelHistory.sample(sLinear3D, float3(prevUV, prevW), level(0.0f));
            const float effWeight = temporalWeight * clamp(1.0f - panCells * 0.18f, 0.45f, 1.0f);
            currVal = mix(currVal, max(prevVal, float4(0.0f)), effWeight);
        }
    }

    outCurrFroxel.write(currVal, gid);
}

kernel void froxel_accumulate_cs(
    uint2 gid [[thread_position_in_grid]],
    constant FroxelAccumulateUniforms &u [[buffer(0)]],
    texture3d<float, access::read> inFroxelVolume [[texture(0)]],
    texture3d<float, access::write> outAccumVolume [[texture(1)]])
{
    const uint gridW = uint(u.uGridDims.x + 0.5f);
    const uint gridH = uint(u.uGridDims.y + 0.5f);
    const uint gridD = uint(u.uGridDims.z + 0.5f);
    if (gid.x >= gridW || gid.y >= gridH)
    {
        return;
    }

    const float sliceThickness = max(u.uGridDims.w, 1.0f);
    float3 accumScattering = float3(0.0f);
    float transmittance = 1.0f;

    // Front-to-back linear orthographic ray march over [nearZ .. farZ].
    for (uint z = 0u; z < gridD; ++z)
    {
        const uint3 coord = uint3(gid.x, gid.y, z);
        const float4 cell = max(inFroxelVolume.read(coord), float4(0.0f));
        const float3 sliceScatter = cell.rgb;
        const float sigmaT = cell.a;

        if (sigmaT > 1e-6f)
        {
            const float sliceTrans = exp(-sigmaT * sliceThickness);
            const float3 sliceIntegral = (sigmaT > 1e-5f)
                ? (sliceScatter * ((1.0f - sliceTrans) / sigmaT))
                : (sliceScatter * sliceThickness);

            accumScattering += transmittance * sliceIntegral;
            transmittance *= sliceTrans;
        }
        else if (any(sliceScatter > float3(0.0f)))
        {
            accumScattering += transmittance * (sliceScatter * sliceThickness);
        }

        outAccumVolume.write(float4(accumScattering, clamp(transmittance, 0.0f, 1.0f)), coord);
    }
}

kernel void froxel_bilateral_upsample_cs(
    uint2 gid [[thread_position_in_grid]],
    constant FroxelBilateralUniforms &u [[buffer(0)]],
    texture3d<float, access::sample> accumVolume [[texture(0)]],
    sampler sLinear3D [[sampler(0)]],
    depth2d<float, access::sample> gbufferDepth [[texture(1)]],
    sampler sNearest2D [[sampler(1)]],
    texture2d<float, access::write> outHalfResFog [[texture(2)]])
{
    const uint halfW = uint(u.uHalfSizeAndInv.x + 0.5f);
    const uint halfH = uint(u.uHalfSizeAndInv.y + 0.5f);
    if (gid.x >= halfW || gid.y >= halfH)
    {
        return;
    }

    const float2 uv = (float2(gid) + float2(0.5f)) * u.uHalfSizeAndInv.zw;
    const float centerDepth = clamp(gbufferDepth.sample(sNearest2D, uv, level(0.0f)), 0.0f, 1.0f);

    const float invTwoSigmaD2 = 1.0f / max(2.0f * u.uGridAndSigmas.y * u.uGridAndSigmas.y, 1e-6f);
    const float invTwoSigmaS2 = 1.0f / max(2.0f * u.uGridAndSigmas.z * u.uGridAndSigmas.z, 1e-6f);
    const float spatialCardinal = exp(-invTwoSigmaS2);
    const float2 tapStep = u.uHalfSizeAndInv.zw;

    // Unroll center tap (reuses centerDepth, weight == 1.0).
    float4 accumColor = accumVolume.sample(sLinear3D, float3(uv, centerDepth), level(0.0f));
    float totalWeight = 1.0f;

    const float2 cardinalOffsets[4] = {
        float2(1.0f, 0.0f),
        float2(-1.0f, 0.0f),
        float2(0.0f, 1.0f),
        float2(0.0f, -1.0f),
    };

    for (uint i = 0u; i < 4u; ++i)
    {
        const float2 sampleUV = clamp(uv + cardinalOffsets[i] * tapStep, float2(0.0f), float2(1.0f));
        const float sampleDepth = clamp(gbufferDepth.sample(sNearest2D, sampleUV, level(0.0f)), 0.0f, 1.0f);
        const float dDiff = sampleDepth - centerDepth;
        const float depthArg = (dDiff * dDiff) * invTwoSigmaD2;
        if (depthArg < 14.0f)
        {
            const float weight = spatialCardinal * exp(-depthArg);
            const float4 fogSample = accumVolume.sample(sLinear3D, float3(sampleUV, sampleDepth), level(0.0f));
            accumColor += fogSample * weight;
            totalWeight += weight;
        }
    }

    const float4 result = accumColor / totalWeight;

    outHalfResFog.write(float4(max(result.rgb, float3(0.0f)), clamp(result.a, 0.0f, 1.0f)), gid);
}
