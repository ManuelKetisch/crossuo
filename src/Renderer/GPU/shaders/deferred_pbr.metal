// SPDX-License-Identifier: AGPL-3.0-or-later
// Offline-compiled Metal 3.0 Deferred Cook-Torrance GGX PBR Lighting Shader
// (MOD-041 / ADR-006):
//   - Consumes all MOD-039 DioramaGBuffer targets (Albedo, WorldNormal, ORM,
//     Emissive, Depth), MOD-041 ShadowMapPass (sun + dual-paraboloid torch
//     atlas), MOD-041 FroxelVolumetricFog (half-res bilateral scattering), and
//     dynamic DioramaPointLight SSBO (torches + MOD-042 spell VFX emitters).
//   - Mandatory ADR-006 §3 #1 Normal-Derivative Specular Roughness AA
//     (Tokuyoshi-Kaplanyan dfdx/dfdy geometric specular antialiasing) prevents
//     sub-pixel specular fireflies before pure-SDL_GPU FSR 1.0 EASU+RCAS!
//
// SDL_GPU Metal Graphics Resource-Slot Contract (verified against SDL_gpu_metal.m):
//   Vertex stage (vs_deferred_pbr):
//     num_uniform_buffers = 0, num_samplers = 0, procedural fullscreen triangle
//   Fragment stage (fs_deferred_pbr):
//     num_uniform_buffers = 1   -> [[buffer(0)]] DeferredPbrUniforms
//     num_storage_buffers = 1   -> [[buffer(1)]] DioramaPointLightGpu[]
//     num_samplers = 9          -> [[texture(0..8)]] + [[sampler(0..8)]]
//       0: gAlbedo, 1: gWorldNormal, 2: gOrm, 3: gEmissive, 4: gDepth,
//       5: sunShadowMap, 6: torchShadowAtlas, 7: froxelFogTex, 8: aoGiTex

#include <metal_stdlib>
using namespace metal;

constant float kPi = 3.14159265359f;
constant uint  kMaxShadowTorches = 8u;
constant uint  kMaxPointLights = 128u;

struct DioramaPointLightGpu
{
    float4 posAndRadius;      // xyz = worldPos (shifted by worldDepthRef), w = radius
    float4 colorAndIntensity; // rgb = linear color, w = intensity
};

struct DeferredPbrUniforms
{
    float4x4 uInvViewProj;
    float4x4 uSunLightViewProj;
    float4   uSunDirAndBias;        // xyz = unit sun dir (toward sun), w = depthBias
    float4   uSunColorAndIntensity; // rgb = linear sun color, w = intensity
    float4   uSkyAmbientAndInt;     // rgb = sky hemisphere ambient, w = ambientIntensity
    float4   uGroundAmbientAndEmis; // rgb = ground hemisphere ambient, w = emissiveIntensity
    float4   uShadowParams;         // x = invSunRes, y = pcfRadiusTexels, z = normalBiasPx, w = invTorchAtlasRes
    float4   uAaAndFogParams;       // x = specAaVarScale, y = specAaMaxVar, z = fogContribution, w = lightCount
    float4   uFeatureFlags;         // x = enableSunShadow, y = enableTorchShadow, z = enableFog, w = activeTorchCount
    float4   uTorchShadowInfo[kMaxShadowTorches];  // x = sourceLightIndex, y = radius, z = reserved, w = active
    float4   uTorchFrontTile[kMaxShadowTorches];   // xy = uvMin, zw = uvScale
    float4   uTorchBackTile[kMaxShadowTorches];    // xy = uvMin, zw = uvScale
    uint4    uTorchLightMask;                      // 128-bit bitmask of shadow-casting point-light indices
};

struct FullscreenVSOut
{
    float4 position [[position]];
    float2 uv;
};

vertex FullscreenVSOut vs_deferred_pbr(uint vid [[vertex_id]])
{
    FullscreenVSOut out;
    const float2 uv = float2((vid == 1u) ? 2.0f : 0.0f, (vid == 2u) ? 2.0f : 0.0f);
    out.uv = uv;
    out.position = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    return out;
}

static inline float3 srgb_to_linear(float3 c)
{
    return pow(clamp(c, float3(0.0f), float3(1.0f)), float3(2.2f));
}

// Mandatory ADR-006 §3 #1 Normal-Derivative Specular Roughness AA (Tokuyoshi-Kaplanyan).
// Takes pre-computed screen-space normal derivatives (dfdx/dfdy evaluated in uniform control flow).
static inline float compute_geometric_specular_roughness_aa(
    float baseRoughness, float3 dndx, float3 dndy, float varianceScale, float maxVariance)
{
    const float variance = max(varianceScale, 0.0f) * (dot(dndx, dndx) + dot(dndy, dndy));
    const float kernelRoughness2 = min(2.0f * variance, max(maxVariance, 0.0f));
    const float r = clamp(baseRoughness, 0.04f, 1.0f);
    return sqrt(clamp(r * r + kernelRoughness2, 0.04f * 0.04f, 1.0f));
}

static inline float distribution_ggx(float ndoth, float roughness)
{
    const float a = roughness * roughness;
    const float a2 = a * a;
    const float denom = ndoth * ndoth * (a2 - 1.0f) + 1.0f;
    return a2 / max(kPi * denom * denom, 1e-12f);
}

static inline float geometry_schlick_ggx(float ndotx, float roughness)
{
    const float r = roughness + 1.0f;
    const float k = (r * r) * 0.125f;
    return ndotx / max(ndotx * (1.0f - k) + k, 1e-6f);
}

static inline float geometry_smith(float ndotv, float ndotl, float roughness)
{
    return geometry_schlick_ggx(ndotv, roughness) * geometry_schlick_ggx(ndotl, roughness);
}

static inline float3 fresnel_schlick(float cosTheta, float3 f0)
{
    const float m = clamp(1.0f - cosTheta, 0.0f, 1.0f);
    const float m2 = m * m;
    return f0 + (1.0f - f0) * (m2 * m2 * m);
}

static inline float3 evaluate_cook_torrance_ggx(
    float3 albedoLinear,
    float roughness,
    float metallic,
    float3 n,
    float3 v,
    float3 l,
    float3 radiance)
{
    const float ndotl = max(dot(n, l), 0.0f);
    if (ndotl <= 1e-5f)
    {
        return float3(0.0f);
    }
    const float ndotv = max(dot(n, v), 1e-4f);
    const float3 hSum = v + l;
    const float hLenSq = dot(hSum, hSum);
    const float3 h = (hLenSq > 1e-10f) ? (hSum * rsqrt(hLenSq)) : n;
    const float ndoth = max(dot(n, h), 0.0f);
    const float vdoth = max(dot(v, h), 0.0f);

    const float3 f0 = mix(float3(0.04f), albedoLinear, metallic);
    const float d = distribution_ggx(ndoth, roughness);
    const float g = geometry_smith(ndotv, ndotl, roughness);
    const float3 f = fresnel_schlick(vdoth, f0);

    const float3 specular = (d * g * f) / max(4.0f * ndotv * ndotl, 1e-4f);
    const float3 kd = (float3(1.0f) - f) * (1.0f - metallic);
    const float3 diffuse = kd * albedoLinear * (1.0f / kPi);

    return (diffuse + specular) * radiance * ndotl;
}

static inline float interleaved_gradient_noise(float2 p)
{
    return fract(52.9829189f * fract(dot(p, float2(0.06711056f, 0.00583715f))));
}

// Precomputed Vogel-disk sample tables (zero per-tap sqrt/sin/cos ALU cost; rotated via 1 sincos/px).
constant float2 kVogelBlocker8[8] = {
    float2( 0.250000f,  0.000000f),
    float2(-0.319290f,  0.292496f),
    float2( 0.048873f, -0.556877f),
    float2( 0.402445f,  0.524918f),
    float2(-0.738535f, -0.130637f),
    float2( 0.699606f, -0.445030f),
    float2(-0.234004f,  0.870484f),
    float2(-0.446258f, -0.859275f),
};

constant float2 kVogelPcf12[12] = {
    float2( 0.144338f,  0.144338f),
    float2(-0.353215f, -0.015470f),
    float2( 0.349730f, -0.293295f),
    float2(-0.070709f,  0.535413f),
    float2(-0.350963f, -0.501822f),
    float2( 0.660858f,  0.146969f),
    float2(-0.637679f,  0.367467f),
    float2( 0.238293f, -0.753801f),
    float2( 0.354483f,  0.763331f),
    float2(-0.821614f, -0.341492f),
    float2( 0.879441f, -0.318722f),
    float2(-0.453325f,  0.867657f),
};

static inline float2 rotate_vogel(float2 v, float cPhi, float sPhi)
{
    return float2(v.x * cPhi - v.y * sPhi, v.x * sPhi + v.y * cPhi);
}

static inline float3 to_metric_3d(float3 worldPos, float worldDepthRef)
{
    const float hPx =
        (worldPos.z * 22.0f - (worldPos.y - worldDepthRef * 22.0f) - 27.94f) * 0.9478673f;
    return float3(worldPos.x, worldPos.y + hPx, hPx);
}

// Fast Percentage-Closer Soft Shadows (PCSS):
//   1. Outward raw-normal + sun-vector receiver bias prevents vertical walls and continuous
//      roof slopes from self-shadowing while keeping crisp contact shadows at wall bases.
//   2. 8-tap LUT blocker search with full-lit AND deep-umbra early-outs skips PCF on ~75% of pixels.
//   3. 12-tap IGN-rotated Vogel-disk PCF (1 sincos/px) gives silky soft penumbras with zero shimmer.
static inline float sample_sun_shadow_pcss(
    depth2d<float, access::sample> sunShadowMap,
    sampler sShadow,
    float4x4 sunVP,
    float3 metricPos,
    float3 rawN,
    float3 sunDir,
    float ndotl,
    float baseBias,
    float normalBiasPx,
    float invRes,
    float pcfRadiusTexels)
{
    const float isVertical = smoothstep(0.95f, 0.80f, rawN.z);
    const float3 outBiasN = normalize(float3(
        rawN.xy * mix(1.0f, 1.85f, isVertical),
        rawN.z * mix(1.0f, 0.55f, isVertical)));
    const float3 biasedPos =
        metricPos + outBiasN * max(normalBiasPx, 1.35f) + sunDir * mix(0.65f, 1.45f, isVertical);
    const float4 clip = sunVP * float4(biasedPos, 1.0f);
    const float invW = (abs(clip.w) > 1e-6f) ? (1.0f / clip.w) : 1.0f;
    const float3 ndc = clip.xyz * invW;
    const float2 uv = float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f);
    if (uv.x < 0.0f || uv.x > 1.0f || uv.y < 0.0f || uv.y > 1.0f || ndc.z < 0.0f || ndc.z > 1.0f)
    {
        return 1.0f;
    }

    const float minBias = max(baseBias * 1.15f, 0.00075f);
    const float slopeBias = clamp(baseBias * (1.25f + (1.0f - ndotl) * 2.2f), minBias, 0.0040f);
    const float cmpDepth = ndc.z - slopeBias;

    // Anchor Vogel-disk rotation to world metric XY so PCSS penumbras never shimmer while walking.
    const float phi = interleaved_gradient_noise(floor(metricPos.xy + 0.5f)) * (2.0f * kPi);
    float cPhi = 1.0f;
    const float sPhi = sincos(phi, cPhi);

    // Stage 1: 8-tap rotated Vogel-disk blocker search
    // Keep search radius >= max penumbraTexels (11.5) so elevated canopy/roof shadows
    // never show a hard outer cutoff ring where blocker search misses before PCF fades out.
    const float searchRadiusTexels = max(pcfRadiusTexels * 6.0f, 12.0f);
    const float searchRadiusUv = invRes * searchRadiusTexels;
    float blockerSum = 0.0f;
    float maxBlockerDepth = 0.0f;
    uint blockerCount = 0u;
    for (uint i = 0u; i < 8u; ++i)
    {
        const float2 off = rotate_vogel(kVogelBlocker8[i], cPhi, sPhi) * searchRadiusUv;
        const float2 sampleUv = clamp(uv + off, float2(0.0f), float2(1.0f));
        const float mapDepth = sunShadowMap.sample(sShadow, sampleUv, level(0.0f));
        if (mapDepth < cmpDepth)
        {
            blockerSum += mapDepth;
            maxBlockerDepth = max(maxBlockerDepth, mapDepth);
            ++blockerCount;
        }
    }

    if (blockerCount == 0u)
    {
        return 1.0f;
    }

    // Stage 2: Dynamic receiver-to-blocker distance -> physical penumbra filter radius
    const float avgBlockerDepth = blockerSum / float(blockerCount);
    const float blockerDist = max(cmpDepth - avgBlockerDepth, 0.0f);
    const float penumbraTexels = clamp(0.95f + blockerDist * 260.0f, 0.95f, 11.5f);

    // Deep-umbra early-out: if all 8 wider search samples are solidly deeper occluders and
    // the PCF filter fits cleanly inside the blocker search disk, skip all 12 PCF fetches.
    if (blockerCount == 8u && (cmpDepth - maxBlockerDepth) > 0.0028f &&
        penumbraTexels <= searchRadiusTexels * 0.78f)
    {
        return 0.0f;
    }

    // Stage 3: 12-tap rotated Vogel-disk PCF
    const float filterRadiusUv = invRes * penumbraTexels;
    float lit = 0.0f;
    for (uint i = 0u; i < 12u; ++i)
    {
        const float2 off = rotate_vogel(kVogelPcf12[i], cPhi, sPhi) * filterRadiusUv;
        const float2 sampleUv = clamp(uv + off, float2(0.0f), float2(1.0f));
        const float mapDepth = sunShadowMap.sample(sShadow, sampleUv, level(0.0f));
        lit += (cmpDepth <= mapDepth) ? 1.0f : 0.0f;
    }
    return lit * (1.0f / 12.0f);
}

static inline float sample_torch_shadow_pcf(
    depth2d<float, access::sample> torchAtlas,
    sampler sShadow,
    float3 lightPos,
    float radius,
    float4 frontTile,
    float4 backTile,
    float3 metricPos,
    float3 n,
    float invAtlasRes)
{
    const float3 samplePos = metricPos + n * 4.5f;
    const float3 rel = samplePos - lightPos;
    const float dist = length(rel);
    // Avoid self-shadowing right on the light fixture or immediate supporting wall tile.
    if (dist <= 22.0f || dist >= radius)
    {
        return 1.0f;
    }

    const float3 dir = rel / dist;
    const bool isFront = (dir.z >= 0.0f);
    const float hemiZ = isFront ? dir.z : -dir.z;
    const float2 parabNdc = dir.xy / max(1.0f + hemiZ, 0.05f);
    const float2 localUv = clamp(float2(parabNdc.x * 0.5f + 0.5f, 0.5f - parabNdc.y * 0.5f), float2(0.01f), float2(0.99f));

    const float4 tile = isFront ? frontTile : backTile;
    const float2 centerUv = tile.xy + localUv * tile.zw;
    const float2 tileMin = tile.xy + float2(invAtlasRes);
    const float2 tileMax = tile.xy + tile.zw - float2(invAtlasRes);

    const float cmpDepth = clamp(dist / max(radius, 1.0f), 0.0f, 1.0f) - 0.025f;
    const float2 offsets[5] = {
        float2(0.0f, 0.0f),
        float2(1.0f, 0.0f),
        float2(-1.0f, 0.0f),
        float2(0.0f, 1.0f),
        float2(0.0f, -1.0f),
    };

    float lit = 0.0f;
    for (uint i = 0u; i < 5u; ++i)
    {
        const float2 tapUv = clamp(centerUv + offsets[i] * invAtlasRes, tileMin, tileMax);
        const float mapDepth = torchAtlas.sample(sShadow, tapUv, level(0.0f));
        lit += (cmpDepth <= mapDepth) ? 1.0f : 0.0f;
    }
    return lit * 0.2f;
}

fragment float4 fs_deferred_pbr(
    FullscreenVSOut in [[stage_in]],
    constant DeferredPbrUniforms &u [[buffer(0)]],
    device const DioramaPointLightGpu *lights [[buffer(1)]],
    texture2d<float, access::sample> gAlbedo [[texture(0)]],
    sampler sAlbedo [[sampler(0)]],
    texture2d<float, access::sample> gWorldNormal [[texture(1)]],
    sampler sWorldNormal [[sampler(1)]],
    texture2d<float, access::sample> gOrm [[texture(2)]],
    sampler sOrm [[sampler(2)]],
    texture2d<float, access::sample> gEmissive [[texture(3)]],
    sampler sEmissive [[sampler(3)]],
    depth2d<float, access::sample> gDepth [[texture(4)]],
    sampler sDepth [[sampler(4)]],
    depth2d<float, access::sample> sunShadowMap [[texture(5)]],
    sampler sSunShadow [[sampler(5)]],
    depth2d<float, access::sample> torchShadowAtlas [[texture(6)]],
    sampler sTorchShadow [[sampler(6)]],
    texture2d<float, access::sample> froxelFogTex [[texture(7)]],
    sampler sFog [[sampler(7)]],
    texture2d<float, access::sample> aoGiTex [[texture(8)]],
    sampler sAoGi [[sampler(8)]])
{
    const float2 uv = in.uv;
    const float depth = clamp(gDepth.sample(sDepth, uv, level(0.0f)), 0.0f, 1.0f);

    // Sample WorldNormal and evaluate dfdx/dfdy strictly in uniform control flow
    // BEFORE the early-out depth branch (MSL 3.0 §6.9.1; G-Buffer clears WorldNormal to +Z).
    const float4 normalSample = gWorldNormal.sample(sWorldNormal, uv, level(0.0f));
    float3 rawN = normalSample.xyz * 2.0f - 1.0f;
    const float nLen = length(rawN);
    rawN = (nLen > 1e-5f) ? (rawN / nLen) : float3(0.0f, 0.0f, 1.0f);
    float3 n = rawN;
    const float3 dndx = dfdx(rawN);
    const float3 dndy = dfdy(rawN);
    const float depthGrad = abs(dfdx(depth)) + abs(dfdy(depth));
    const float aoEdgeClean = 1.0f - smoothstep(0.00025f, 0.0010f, depthGrad);

    const float4 fogSample = (u.uFeatureFlags.z > 0.5f)
        ? froxelFogTex.sample(sFog, uv, level(0.0f))
        : float4(0.0f, 0.0f, 0.0f, 1.0f);
    const float fogWeight = clamp(u.uAaAndFogParams.z, 0.0f, 1.0f);
    const float3 fogInScatter = max(fogSample.rgb, float3(0.0f)) * fogWeight;
    const float fogTrans = mix(1.0f, clamp(fogSample.a, 0.0f, 1.0f), fogWeight);

    const bool useSceneAlbedo = (u.uTorchShadowInfo[0].z > 0.5f);
    const float4 albedoSample = gAlbedo.sample(sAlbedo, uv, level(0.0f));

    // Unwritten G-Buffer pixels (depth == 1.0):
    //   - When lighting the real textured UO scene (useSceneAlbedo), preserve true black
    //     map edges as pure black (zero grey void fill!) and smoothly shade any tall UO
    //     sprite/roof/tree pixel that extends beyond the approximate 3D G-Buffer silhouette.
    //   - In standalone G-Buffer-only mode (warm-up self-test), return ambient + fog.
    if (depth >= 0.9999f)
    {
        if (!useSceneAlbedo)
        {
            const float3 bg = u.uGroundAmbientAndEmis.rgb * u.uSkyAmbientAndInt.w;
            const float3 outBg = bg * fogTrans + fogInScatter;
            return float4(max(outBg, float3(0.0f)), 1.0f);
        }

        const float3 rawScene = max(albedoSample.rgb, float3(0.0f));
        const float peakRaw = max(rawScene.r, max(rawScene.g, rawScene.b));
        if (peakRaw <= 0.002f)
        {
            return float4(0.0f, 0.0f, 0.0f, 1.0f);
        }

        // Decode sRGB LDR albedo strictly within [0, 1] and extract already-linear HDR emissive
        // above a clean margin (1.12) without raising HDR > 1.0 to the 2.2 power.
        const float3 spriteAlb = pow(min(rawScene, float3(1.0f)), float3(2.2f));
        const float3 spriteEmis = max(rawScene - float3(1.12f), float3(0.0f));
        const float3 upN = float3(0.0f, 0.0f, 1.0f);
        const float3 upV = float3(0.0f, 0.0f, 1.0f);
        const float sunDirLenSqBg = dot(u.uSunDirAndBias.xyz, u.uSunDirAndBias.xyz);
        const float3 sunDirBg = (sunDirLenSqBg > 1e-10f)
            ? (u.uSunDirAndBias.xyz * rsqrt(sunDirLenSqBg))
            : upN;
        float3 litBg = spriteAlb * u.uSkyAmbientAndInt.rgb * (u.uSkyAmbientAndInt.w * 0.96f);
        if (u.uSunColorAndIntensity.w > 1e-4f)
        {
            const float3 sunRadBg = u.uSunColorAndIntensity.rgb * u.uSunColorAndIntensity.w;
            litBg += evaluate_cook_torrance_ggx(spriteAlb, 0.68f, 0.0f, upN, upV, sunDirBg, sunRadBg);
        }
        litBg += spriteEmis;
        const float3 outSprite = max(litBg * fogTrans + fogInScatter, float3(0.0f));
        return float4(outSprite, 1.0f);
    }

    const float4 ormSample = gOrm.sample(sOrm, uv, level(0.0f));
    // Skip redundant 64-bit G-Buffer emissive fetch when lighting live textured UO scenes
    // (sceneEmissive is decoded directly from sceneColor above the 1.12 HDR threshold).
    const float4 emissiveSample = useSceneAlbedo
        ? float4(0.0f)
        : gEmissive.sample(sEmissive, uv, level(0.0f));

    // Reconstruct world-space position (in worldDepthRef-shifted orthographic space).
    const float4 clipPos = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f);
    const float4 worldH = u.uInvViewProj * clipPos;
    const float invW = (abs(worldH.w) > 1e-6f) ? (1.0f / worldH.w) : 1.0f;
    const float3 worldPos = worldH.xyz * invW;

    float ao = clamp(ormSample.r, 0.0f, 1.0f);
    float metallic = clamp(ormSample.b, 0.0f, 1.0f);
    float wetness = clamp(ormSample.a, 0.0f, 1.0f);
    const float isVerticalWall = smoothstep(0.95f, 0.82f, rawN.z);

    float3 albedoLinear = float3(0.0f);
    float3 sceneEmissive = float3(0.0f);
    if (useSceneAlbedo)
    {
        const float3 rawScene = max(albedoSample.rgb, float3(0.0f));
        const float peakRaw = max(rawScene.r, max(rawScene.g, rawScene.b));
        if (peakRaw <= 0.002f)
        {
            return float4(0.0f, 0.0f, 0.0f, 1.0f);
        }
        // Decode LDR sRGB albedo strictly in [0, 1]; extract already-linear HDR emissive
        // strictly above 1.12 so sunlit plaster/stone never triggers false emissive bloom.
        albedoLinear = pow(min(rawScene, float3(1.0f)), float3(2.2f));
        sceneEmissive = max(rawScene - float3(1.12f), float3(0.0f));
        // Soften coarse 3D proxy normals smoothly toward +Z so authentic UO wall/roof/floor
        // sprites (which already carry baked directional pixel shading & 4x normal relief)
        // catch 3D PBR highlights, shadows, and point lights without double-darkening shadow walls.
        n = normalize(mix(rawN, float3(0.0f, 0.0f, 1.0f), 0.64f));
        ao = mix(1.0f, ao, 0.45f);
        metallic *= 0.55f;
        wetness *= 0.60f;
    }
    else
    {
        albedoLinear = srgb_to_linear(albedoSample.rgb);
    }
    albedoLinear *= mix(1.0f, 0.65f, wetness * (1.0f - metallic));

    float baseRoughness = clamp(ormSample.g, 0.04f, 1.0f);
    baseRoughness = mix(baseRoughness, min(baseRoughness, 0.16f), wetness);

    // Mandatory ADR-006 §3 #1 Normal-Derivative Specular Roughness AA.
    const float roughness = compute_geometric_specular_roughness_aa(
        baseRoughness, dndx, dndy, u.uAaAndFogParams.x, u.uAaAndFogParams.y);

    // Orthographic camera view direction is constant +Z toward the eye.
    const float3 viewDir = float3(0.0f, 0.0f, 1.0f);

    // 1. Hemisphere IBL ambient modulated by G-Buffer AO + Half-Res GTAO + 1-Bounce SSGI.
    const float worldDepthRef = u.uTorchShadowInfo[1].z;
    const float3 metricPos = to_metric_3d(worldPos, worldDepthRef);
    const bool useAoGi = (u.uTorchShadowInfo[2].z > 0.5f);
    const float4 aoGiSample = useAoGi
        ? aoGiTex.sample(sAoGi, uv, level(0.0f))
        : float4(0.0f, 0.0f, 0.0f, 1.0f);
    // Suppress half-res bilinear AO/GI halo bleeding across sharp roof-eave/wall silhouette edges.
    const float gtaoVis = mix(1.0f, clamp(aoGiSample.a, 0.52f, 1.0f), aoEdgeClean);
    const float combinedAo = clamp(ao * gtaoVis, 0.48f, 1.0f);

    // Keep a generous sky hemisphere floor on vertical masonry walls & cliffs so shadow-side
    // SE brick/stone walls retain crisp brick readability instead of crushing black.
    const float hemiT = clamp(n.z * 0.5f + 0.5f, mix(0.28f, 0.52f, isVerticalWall), 1.0f);
    const float3 hemiAmbient = mix(u.uGroundAmbientAndEmis.rgb, u.uSkyAmbientAndInt.rgb, hemiT);
    const float3 f0 = mix(float3(0.04f), albedoLinear, metallic);
    const float3 ambF = fresnel_schlick(max(dot(n, viewDir), 0.0f), f0);
    const float3 ambKd = (float3(1.0f) - ambF) * (1.0f - metallic);
    const float wallAmbLift = 1.0f + isVerticalWall * 0.24f;
    float3 litColor = (ambKd * albedoLinear + ambF * (1.0f - roughness) * 0.32f) *
                      hemiAmbient * (u.uSkyAmbientAndInt.w * combinedAo * wallAmbLift);

    // Energy-conserving 1-bounce diffuse SSGI indirect bounce from nearby sunlit walls,
    // grass, roofs, and glowing torches/fire.
    if (useAoGi)
    {
        const float3 ssgiRadiance = max(aoGiSample.rgb, float3(0.0f)) * aoEdgeClean;
        litColor += ambKd * albedoLinear * ssgiRadiance * (0.48f + 0.52f * gtaoVis);
    }

    // 2. Directional Sun GGX + PCSS Distance-Based Soft Shadows + Cool Sapphire Shadow Fill.
    const float sunDirLenSq = dot(u.uSunDirAndBias.xyz, u.uSunDirAndBias.xyz);
    const float3 sunDir = (sunDirLenSq > 1e-10f)
        ? (u.uSunDirAndBias.xyz * rsqrt(sunDirLenSq))
        : float3(0.0f, 0.0f, 1.0f);
    const float rawSunDot = dot(n, sunDir);
    const float sunNdotL = max(rawSunDot, 0.0f);
    if (u.uSunColorAndIntensity.w > 1e-4f)
    {
        float sunShadowRaw = 1.0f;
        if (u.uFeatureFlags.x > 0.5f)
        {
            if (sunNdotL > 1e-5f)
            {
                sunShadowRaw = sample_sun_shadow_pcss(
                    sunShadowMap,
                    sSunShadow,
                    u.uSunLightViewProj,
                    metricPos,
                    rawN,
                    sunDir,
                    max(sunNdotL, 0.05f),
                    u.uSunDirAndBias.w,
                    u.uShadowParams.z,
                    u.uShadowParams.x,
                    u.uShadowParams.y);
            }
            else
            {
                sunShadowRaw = 0.0f;
            }
        }

        if (sunNdotL > 1e-5f)
        {
            // Crisp high-contrast shadows on horizontal ground/streets (0.15 floor) while
            // lifting shadow floor on vertical walls (0.34) where UO art already bakes side shading.
            const float shadowFloor = mix(0.15f, 0.34f, isVerticalWall);
            const float sunShadow = mix(shadowFloor, 1.0f, sunShadowRaw);
            const float3 sunRadiance = u.uSunColorAndIntensity.rgb * (u.uSunColorAndIntensity.w * sunShadow);
            litColor += evaluate_cook_torrance_ggx(albedoLinear, roughness, metallic, n, viewDir, sunDir, sunRadiance);
        }

        // Gentle wrap-diffuse indirect sky/earth scatter keeps steep cliff embankments and
        // shadow-side vertical masonry walls sculpted and readable instead of crushed black.
        const float wrapScatter = clamp((rawSunDot + 0.38f) / 1.38f, 0.0f, 1.0f) * (1.0f - sunNdotL);
        const float wallWrapBoost = wrapScatter + isVerticalWall * (1.0f - sunShadowRaw) * 0.28f;
        if (wallWrapBoost > 1e-4f)
        {
            const float3 wrapTint = mix(u.uGroundAmbientAndEmis.rgb, u.uSkyAmbientAndInt.rgb, 0.58f);
            litColor += ambKd * albedoLinear * wrapTint *
                        (u.uSunColorAndIntensity.w * 0.13f * wallWrapBoost * combinedAo);
        }

        // Luminous cool Rayleigh sky fill inside cast PCSS shadows for SOTA HD-2D shadow color.
        const float shadowMask = (1.0f - sunShadowRaw) * (0.35f + 0.65f * sunNdotL);
        if (shadowMask > 1e-4f)
        {
            const float3 coolShadowFill = u.uSkyAmbientAndInt.rgb * float3(0.86f, 1.02f, 1.26f);
            const float fillGain = mix(0.24f, 0.34f, isVerticalWall);
            litColor += ambKd * albedoLinear * coolShadowFill *
                        (u.uSkyAmbientAndInt.w * fillGain * shadowMask * combinedAo);
        }
    }

    // 3. Local Dynamic Point Lights (Torches + Lampposts + MOD-042 Spell VFX) in true metric-3D space.
    const uint lightCount = min(uint(u.uAaAndFogParams.w + 0.5f), kMaxPointLights);
    const uint activeTorchCount = min(uint(u.uFeatureFlags.w + 0.5f), kMaxShadowTorches);
    const bool useTorchShadows = (u.uFeatureFlags.y > 0.5f) && (activeTorchCount > 0u);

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
        const float3 lDir = toLight * invDist;
        const float rawPointDot = dot(n, lDir);
        const float wrapPoint = clamp((rawPointDot + 0.25f) * 0.8f, 0.0f, 1.0f);
        if (wrapPoint <= 1e-4f)
        {
            continue;
        }

        const float ratio2 = distSq / radiusSq;
        const float window = max(1.0f - ratio2 * ratio2, 0.0f);
        const float atten = (window * window) / (distSq * 0.000085f + 1.0f);

        float torchShadow = 1.0f;
        const bool isShadowTorch =
            useTorchShadows && ((u.uTorchLightMask[i >> 5u] & (1u << (i & 31u))) != 0u);
        if (isShadowTorch && dist > 22.0f)
        {
            for (uint s = 0u; s < activeTorchCount; ++s)
            {
                if (u.uTorchShadowInfo[s].w > 0.5f &&
                    int(u.uTorchShadowInfo[s].x + 0.5f) == int(i))
                {
                    torchShadow = sample_torch_shadow_pcf(
                        torchShadowAtlas,
                        sTorchShadow,
                        l.posAndRadius.xyz,
                        radius,
                        u.uTorchFrontTile[s],
                        u.uTorchBackTile[s],
                        metricPos,
                        rawN,
                        u.uShadowParams.w);
                    torchShadow = mix(0.24f, 1.0f, torchShadow);
                    break;
                }
            }
        }

        const float3 lightRad = l.colorAndIntensity.rgb * (intensity * atten * torchShadow);
        if (rawPointDot > 1e-5f)
        {
            litColor += evaluate_cook_torrance_ggx(albedoLinear, roughness, metallic, n, viewDir, lDir, lightRad);
        }
        else
        {
            // Subtle warm lantern wrap onto grazing steep embankments & adjacent masonry
            litColor += ambKd * albedoLinear * (1.0f / kPi) * lightRad * (wrapPoint * 0.45f);
        }
    }

    // 4. HDR Emissive + Froxel Volumetric Fog Composition.
    // In live textured scene mode (useSceneAlbedo), sceneEmissive already holds pixel-accurate
    // HDR emissive radiance from real UO art, 4x _e maps, lamps, fires, and spell VFX. Never
    // stamp untextured 3D G-Buffer proxy emissive polygons over real textured windows/roofs.
    const float3 proxyEmissive = useSceneAlbedo
        ? float3(0.0f)
        : (max(emissiveSample.rgb, float3(0.0f)) * max(u.uGroundAmbientAndEmis.w, 0.0f));
    litColor += sceneEmissive + proxyEmissive;
    const float3 finalHdr = max(litColor * fogTrans + fogInScatter, float3(0.0f));
    return float4(finalHdr, 1.0f);
}
