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
//     num_samplers = 8          -> [[texture(0..7)]] + [[sampler(0..7)]]
//       0: gAlbedo, 1: gWorldNormal, 2: gOrm, 3: gEmissive, 4: gDepth,
//       5: sunShadowMap, 6: torchShadowAtlas, 7: froxelFogTex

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

static inline float sample_sun_shadow_pcf(
    depth2d<float, access::sample> sunShadowMap,
    sampler sShadow,
    float4x4 sunVP,
    float3 worldPos,
    float3 n,
    float ndotl,
    float baseBias,
    float normalBiasPx,
    float invRes,
    float pcfRadiusTexels)
{
    const float3 biasedPos = worldPos + n * normalBiasPx;
    const float4 clip = sunVP * float4(biasedPos, 1.0f);
    const float invW = (abs(clip.w) > 1e-6f) ? (1.0f / clip.w) : 1.0f;
    const float3 ndc = clip.xyz * invW;
    const float2 uv = float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f);
    if (uv.x < 0.0f || uv.x > 1.0f || uv.y < 0.0f || uv.y > 1.0f || ndc.z < 0.0f || ndc.z > 1.0f)
    {
        return 1.0f;
    }

    const float slopeBias = clamp(baseBias * (1.0f + (1.0f - ndotl) * 2.5f), baseBias, 0.0045f);
    const float cmpDepth = ndc.z - slopeBias;
    const float stepUv = invRes * max(pcfRadiusTexels, 0.5f);

    float lit = 0.0f;
    for (int y = -1; y <= 1; ++y)
    {
        for (int x = -1; x <= 1; ++x)
        {
            const float2 sampleUv = clamp(uv + float2(float(x), float(y)) * stepUv, float2(0.0f), float2(1.0f));
            const float mapDepth = sunShadowMap.sample(sShadow, sampleUv, level(0.0f));
            lit += (cmpDepth <= mapDepth) ? 1.0f : 0.0f;
        }
    }
    return lit * (1.0f / 9.0f);
}

static inline float sample_torch_shadow_pcf(
    depth2d<float, access::sample> torchAtlas,
    sampler sShadow,
    float3 lightPos,
    float radius,
    float4 frontTile,
    float4 backTile,
    float3 worldPos,
    float invAtlasRes)
{
    const float3 rel = worldPos - lightPos;
    const float dist = length(rel);
    if (dist <= 1e-3f || dist >= radius)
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

    const float cmpDepth = clamp(dist / max(radius, 1.0f), 0.0f, 1.0f) - 0.012f;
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
    sampler sFog [[sampler(7)]])
{
    const float2 uv = in.uv;
    const float depth = clamp(gDepth.sample(sDepth, uv, level(0.0f)), 0.0f, 1.0f);

    // Sample WorldNormal and evaluate dfdx/dfdy strictly in uniform control flow
    // BEFORE the early-out depth branch (MSL 3.0 §6.9.1; G-Buffer clears WorldNormal to +Z).
    const float4 normalSample = gWorldNormal.sample(sWorldNormal, uv, level(0.0f));
    float3 n = normalSample.xyz * 2.0f - 1.0f;
    const float nLen = length(n);
    n = (nLen > 1e-5f) ? (n / nLen) : float3(0.0f, 0.0f, 1.0f);
    const float3 dndx = dfdx(n);
    const float3 dndy = dfdy(n);

    const float4 fogSample = (u.uFeatureFlags.z > 0.5f)
        ? froxelFogTex.sample(sFog, uv, level(0.0f))
        : float4(0.0f, 0.0f, 0.0f, 1.0f);
    const float fogWeight = clamp(u.uAaAndFogParams.z, 0.0f, 1.0f);
    const float3 fogInScatter = max(fogSample.rgb, float3(0.0f)) * fogWeight;
    const float fogTrans = mix(1.0f, clamp(fogSample.a, 0.0f, 1.0f), fogWeight);

    // Unwritten background pixels (depth == 1.0): return ambient sky + volumetric fog.
    if (depth >= 0.9999f)
    {
        const float3 bg = u.uGroundAmbientAndEmis.rgb * u.uSkyAmbientAndInt.w;
        const float3 outBg = bg * fogTrans + fogInScatter;
        return float4(max(outBg, float3(0.0f)), 1.0f);
    }

    const float4 albedoSample = gAlbedo.sample(sAlbedo, uv, level(0.0f));
    const float4 ormSample = gOrm.sample(sOrm, uv, level(0.0f));
    const float4 emissiveSample = gEmissive.sample(sEmissive, uv, level(0.0f));

    // Reconstruct world-space position (in worldDepthRef-shifted orthographic space).
    const float4 clipPos = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f);
    const float4 worldH = u.uInvViewProj * clipPos;
    const float invW = (abs(worldH.w) > 1e-6f) ? (1.0f / worldH.w) : 1.0f;
    const float3 worldPos = worldH.xyz * invW;

    const float ao = clamp(ormSample.r, 0.0f, 1.0f);
    const float metallic = clamp(ormSample.b, 0.0f, 1.0f);
    const float wetness = clamp(ormSample.a, 0.0f, 1.0f);

    float3 albedoLinear = srgb_to_linear(albedoSample.rgb);
    albedoLinear *= mix(1.0f, 0.65f, wetness * (1.0f - metallic));

    float baseRoughness = clamp(ormSample.g, 0.04f, 1.0f);
    baseRoughness = mix(baseRoughness, min(baseRoughness, 0.16f), wetness);

    // Mandatory ADR-006 §3 #1 Normal-Derivative Specular Roughness AA.
    const float roughness = compute_geometric_specular_roughness_aa(
        baseRoughness, dndx, dndy, u.uAaAndFogParams.x, u.uAaAndFogParams.y);

    // Orthographic camera view direction is constant +Z toward the eye.
    const float3 viewDir = float3(0.0f, 0.0f, 1.0f);

    // 1. Hemisphere IBL ambient modulated by G-Buffer AO and energy conservation.
    const float hemiT = clamp(n.z * 0.5f + 0.5f, 0.0f, 1.0f);
    const float3 hemiAmbient = mix(u.uGroundAmbientAndEmis.rgb, u.uSkyAmbientAndInt.rgb, hemiT);
    const float3 f0 = mix(float3(0.04f), albedoLinear, metallic);
    const float3 ambF = fresnel_schlick(max(dot(n, viewDir), 0.0f), f0);
    const float3 ambKd = (float3(1.0f) - ambF) * (1.0f - metallic);
    float3 litColor = (ambKd * albedoLinear + ambF * (1.0f - roughness) * 0.35f) *
                      hemiAmbient * (u.uSkyAmbientAndInt.w * ao);

    // 2. Directional Sun GGX + PCF Soft Shadows.
    const float sunDirLenSq = dot(u.uSunDirAndBias.xyz, u.uSunDirAndBias.xyz);
    const float3 sunDir = (sunDirLenSq > 1e-10f)
        ? (u.uSunDirAndBias.xyz * rsqrt(sunDirLenSq))
        : float3(0.0f, 0.0f, 1.0f);
    const float sunNdotL = max(dot(n, sunDir), 0.0f);
    if (sunNdotL > 1e-5f && u.uSunColorAndIntensity.w > 1e-4f)
    {
        float sunShadow = 1.0f;
        if (u.uFeatureFlags.x > 0.5f)
        {
            sunShadow = sample_sun_shadow_pcf(
                sunShadowMap,
                sSunShadow,
                u.uSunLightViewProj,
                worldPos,
                n,
                sunNdotL,
                u.uSunDirAndBias.w,
                u.uShadowParams.z,
                u.uShadowParams.x,
                u.uShadowParams.y);
        }
        const float3 sunRadiance = u.uSunColorAndIntensity.rgb * (u.uSunColorAndIntensity.w * sunShadow);
        litColor += evaluate_cook_torrance_ggx(albedoLinear, roughness, metallic, n, viewDir, sunDir, sunRadiance);
    }

    // 3. Local Dynamic Point Lights (Torches + MOD-042 Spell VFX Emitters) + Torch Shadow Atlas.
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
        const float3 toLight = l.posAndRadius.xyz - worldPos;
        const float distSq = dot(toLight, toLight);
        const float radiusSq = radius * radius;
        if (distSq >= radiusSq)
        {
            continue;
        }
        const float dist = sqrt(max(distSq, 1e-4f));
        const float3 lDir = toLight / dist;
        if (dot(n, lDir) <= 1e-5f)
        {
            continue;
        }

        const float ratio = dist / radius;
        const float ratio2 = ratio * ratio;
        const float window = max(1.0f - ratio2 * ratio2, 0.0f);
        const float atten = (window * window) / (distSq * 0.0004f + 1.0f);

        float torchShadow = 1.0f;
        if (useTorchShadows)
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
                        worldPos,
                        u.uShadowParams.w);
                    break;
                }
            }
        }

        const float3 lightRad = l.colorAndIntensity.rgb * (intensity * atten * torchShadow);
        litColor += evaluate_cook_torrance_ggx(albedoLinear, roughness, metallic, n, viewDir, lDir, lightRad);
    }

    // 4. HDR Emissive + Froxel Volumetric Fog Composition.
    litColor += max(emissiveSample.rgb, float3(0.0f)) * max(u.uGroundAmbientAndEmis.w, 0.0f);
    const float3 finalHdr = max(litColor * fogTrans + fogInScatter, float3(0.0f));
    return float4(finalHdr, 1.0f);
}
