// SPDX-License-Identifier: AGPL-3.0-or-later
// Offline-compiled Metal 3.0 post-processing & upscaling shaders for CrossUO SDL_GPU (MOD-030 / ADR-001b).
//
// Includes:
//   - Play-plane tilt-shift DoF + atmospheric depth haze + MOD-028 dynamic VisualViewRange horizon fog-of-war
//   - 5-level Karis prefilter + Jimenez 13-tap downsample + 3x3 tent additive upsample HDR bloom
//   - ACES filmic chiaroscuro tone mapping (Narkowicz 2015) with explicit per-component NaN/Inf sanitization
//   - Nearest / Sharp-Bilinear / MMpx (McGuire & Mara 2021) pixel-art upscaling

#include <metal_stdlib>
using namespace metal;

static inline float sanitize_comp(float x, float lo, float hi)
{
    float clean = (isnan(x) || isinf(x)) ? 0.0f : x;
    return clamp(clean, lo, hi);
}

static inline float3 sanitize_hdr(float3 c)
{
    return float3(
        sanitize_comp(c.x, 0.0f, 65504.0f),
        sanitize_comp(c.y, 0.0f, 65504.0f),
        sanitize_comp(c.z, 0.0f, 65504.0f));
}

static inline float3 sanitize_ldr(float3 c)
{
    return float3(
        sanitize_comp(c.x, 0.0f, 1.0f),
        sanitize_comp(c.y, 0.0f, 1.0f),
        sanitize_comp(c.z, 0.0f, 1.0f));
}

// Decode sceneFb values where LDR [0, 1] is sRGB-encoded and values > 1.0 carry already-linear
// HDR emissive radiance, avoiding pow(>1.0, 2.2) nuclear blowouts in Tier A.
static inline float3 decode_scene_hdr(float3 raw)
{
    float3 ldr = pow(min(raw, float3(1.0f)), float3(2.2f));
    float3 hdrExcess = max(raw - float3(1.0f), float3(0.0f));
    return ldr + hdrExcess;
}

// ===========================================================================
// Shared Fullscreen Triangle Vertex Shader (Metal top-left UV=(0,0) at NDC (-1,+1))
// ===========================================================================

struct FullscreenVSOut
{
    float4 position [[position]];
    float2 uv;
};

vertex FullscreenVSOut vs_hd2d_fullscreen(uint vid [[vertex_id]])
{
    FullscreenVSOut out;
    float2 uv = float2((vid == 1u) ? 2.0f : 0.0f, (vid == 2u) ? 2.0f : 0.0f);
    out.uv = uv;
    out.position = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    return out;
}

// ===========================================================================
// 1. MOD-011 + MOD-028: DoF / Atmospheric Depth Haze / Dynamic Horizon Fog-of-War
// ===========================================================================

struct DofLitHazeUniforms
{
    float4 uFlags;         // x=hasLightmap, y=sceneIsLinear, z=focusY(GL bottom-up), w=hazeStrength
    float4 uViewportTiles; // x=orthoSpanX, y=orthoSpanY, z=horizonStartTiles, w=horizonEndTiles
    float4 uMistParams;    // rgb=mistColorLinear, a=horizonFogStrength
    float4 uFocusCenter;   // xy=focusUV(GL bottom-up), zw=reserved
};

fragment float4 fs_dof_lit_haze(
    FullscreenVSOut in [[stage_in]],
    constant DofLitHazeUniforms &u [[buffer(0)]],
    texture2d<float> uSceneTex [[texture(0)]],
    sampler sScene [[sampler(0)]],
    texture2d<float> uLightmapTex [[texture(1)]],
    sampler sLightmap [[sampler(1)]])
{
    float3 raw = sanitize_hdr(uSceneTex.sample(sScene, in.uv).rgb);
    float3 lin = (u.uFlags.y > 0.5f) ? raw : decode_scene_hdr(raw);
    if (u.uFlags.x > 0.5f)
    {
        float3 lm = clamp(sanitize_hdr(uLightmapTex.sample(sLightmap, in.uv).rgb), float3(0.0f), float3(64.0f));
        lin *= lm;
    }
    lin = sanitize_hdr(lin);

    float rawLuma = dot(raw, float3(0.2126f, 0.7152f, 0.0722f));
    float litLuma = dot(lin, float3(0.2126f, 0.7152f, 0.0722f));
    float voidMask = smoothstep(0.001f, 0.006f, max(rawLuma, litLuma));

    // Convert Metal top-down V into GL bottom-up V so focusY/farBias/focusCenter match GL3 1:1.
    float2 glUV = float2(in.uv.x, 1.0f - in.uv.y);
    float dy = abs(glUV.y - u.uFlags.z);
    float farBias = smoothstep(u.uFlags.z + 0.14f, max(u.uFlags.z + 0.15f, 1.0f), glUV.y) * 0.55f;
    float hazeBand = smoothstep(0.22f, 0.50f, dy) * 0.60f + farBias;
    float hazeWeight = clamp(hazeBand, 0.0f, 1.0f) * u.uFlags.w * voidMask;

    float2 pxOffset = (glUV - u.uFocusCenter.xy) * u.uViewportTiles.xy;
    float isoCheb = (abs(pxOffset.x) + abs(pxOffset.y)) / 44.0f;
    float isoEuclid = length(pxOffset) / 31.112698f;
    float tileDist = mix(isoEuclid, isoCheb, 0.35f);
    float horizonWeight = smoothstep(u.uViewportTiles.z, u.uViewportTiles.w, tileDist)
                        * clamp(u.uMistParams.a, 0.0f, 1.0f) * voidMask;

    float totalMist = clamp(max(horizonWeight, hazeWeight), 0.0f, 0.92f);
    float3 outCol = mix(lin, u.uMistParams.rgb, totalMist);
    return float4(sanitize_hdr(outCol), 1.0f);
}

struct DofBlurUniforms
{
    float4 uBlurStep; // xy = blur step in UV space
};

fragment float4 fs_dof_blur(
    FullscreenVSOut in [[stage_in]],
    constant DofBlurUniforms &u [[buffer(0)]],
    texture2d<float> uSrcTex [[texture(0)]],
    sampler sSrc [[sampler(0)]])
{
    float2 stepUV = u.uBlurStep.xy;
    float3 acc = sanitize_hdr(uSrcTex.sample(sSrc, in.uv).rgb) * 0.2270270270f;
    float2 off1 = stepUV * 1.3846153846f;
    float2 off2 = stepUV * 3.2307692308f;
    acc += sanitize_hdr(uSrcTex.sample(sSrc, in.uv + off1).rgb) * 0.3162162162f;
    acc += sanitize_hdr(uSrcTex.sample(sSrc, in.uv - off1).rgb) * 0.3162162162f;
    acc += sanitize_hdr(uSrcTex.sample(sSrc, in.uv + off2).rgb) * 0.0702702703f;
    acc += sanitize_hdr(uSrcTex.sample(sSrc, in.uv - off2).rgb) * 0.0702702703f;
    return float4(sanitize_hdr(acc), 1.0f);
}

struct DofCombineUniforms
{
    float4 uDofParams; // x=focusY(GL bottom-up), y=focusHalfBand, z=focusFalloffEnd, w=dofIntensity
};

fragment float4 fs_dof_combine(
    FullscreenVSOut in [[stage_in]],
    constant DofCombineUniforms &u [[buffer(0)]],
    texture2d<float> uSharpTex [[texture(0)]],
    sampler sSharp [[sampler(0)]],
    texture2d<float> uBlurTex [[texture(1)]],
    sampler sBlur [[sampler(1)]])
{
    float3 sharp = sanitize_hdr(uSharpTex.sample(sSharp, in.uv).rgb);
    float glUvY = 1.0f - in.uv.y;
    float dist = abs(glUvY - u.uDofParams.x);
    float coc = smoothstep(u.uDofParams.y, u.uDofParams.z, dist) * clamp(u.uDofParams.w, 0.0f, 1.0f);
    float sharpLuma = dot(sharp, float3(0.2126f, 0.7152f, 0.0722f));
    float voidMask = smoothstep(0.0005f, 0.004f, sharpLuma);
    coc *= voidMask;

    float3 outCol = sharp;
    if (coc > 0.0005f)
    {
        float3 blurred = sanitize_hdr(uBlurTex.sample(sBlur, in.uv).rgb);
        outCol = mix(sharp, blurred, coc);
    }
    return float4(sanitize_hdr(outCol), 1.0f);
}

// ===========================================================================
// 2. MOD-009: 5-Level Karis/Jimenez Bloom + ACES Filmic Chiaroscuro Tonemap
// ===========================================================================

struct BloomPrefilterUniforms
{
    float4 uTexelAndLinear;  // xy = texelSize, z = sceneIsLinear, w = reserved
    float4 uPrefilterParams; // x = threshold, y = softKnee, z = hasLightmap, w = exposure
};

static inline float3 sample_lit_hdr(
    texture2d<float> uSceneTex,
    sampler sScene,
    texture2d<float> uLightmapTex,
    sampler sLightmap,
    float2 uv,
    float sceneIsLinear,
    float hasLightmap)
{
    float3 raw = sanitize_hdr(uSceneTex.sample(sScene, uv).rgb);
    float3 lin = (sceneIsLinear > 0.5f) ? raw : decode_scene_hdr(raw);
    if (hasLightmap > 0.5f)
    {
        float3 lm = clamp(sanitize_hdr(uLightmapTex.sample(sLightmap, uv).rgb), float3(0.0f), float3(64.0f));
        lin *= lm;
    }
    return sanitize_hdr(lin);
}

static inline float3 soft_threshold(float3 c, float threshold, float softKnee)
{
    float luma = dot(c, float3(0.2126f, 0.7152f, 0.0722f));
    float halfKnee = min(softKnee * 0.5f, max(threshold - 1.02f, 0.0f));
    float soft = clamp(luma - (threshold - halfKnee), 0.0f, 2.0f * halfKnee);
    float quad = (halfKnee > 1e-5f) ? (soft * soft) / (4.0f * halfKnee) : 0.0f;
    float contrib = max(quad, luma - threshold);
    return c * (contrib / max(luma, 1e-5f));
}

static inline float karis_weight(float3 c)
{
    float luma = dot(c, float3(0.2126f, 0.7152f, 0.0722f));
    return 1.0f / (1.0f + max(luma, 0.0f));
}

fragment float4 fs_bloom_prefilter(
    FullscreenVSOut in [[stage_in]],
    constant BloomPrefilterUniforms &u [[buffer(0)]],
    texture2d<float> uSceneTex [[texture(0)]],
    sampler sScene [[sampler(0)]],
    texture2d<float> uLightmapTex [[texture(1)]],
    sampler sLightmap [[sampler(1)]])
{
    float2 d = u.uTexelAndLinear.xy;
    float linFlag = u.uTexelAndLinear.z;
    float thr = u.uPrefilterParams.x;
    float knee = u.uPrefilterParams.y;
    float hasLm = u.uPrefilterParams.z;

    float3 a  = soft_threshold(sample_lit_hdr(uSceneTex, sScene, uLightmapTex, sLightmap, in.uv + float2(-2.0f * d.x,  2.0f * d.y), linFlag, hasLm), thr, knee);
    float3 b  = soft_threshold(sample_lit_hdr(uSceneTex, sScene, uLightmapTex, sLightmap, in.uv + float2( 0.0f,        2.0f * d.y), linFlag, hasLm), thr, knee);
    float3 c  = soft_threshold(sample_lit_hdr(uSceneTex, sScene, uLightmapTex, sLightmap, in.uv + float2( 2.0f * d.x,  2.0f * d.y), linFlag, hasLm), thr, knee);
    float3 d0 = soft_threshold(sample_lit_hdr(uSceneTex, sScene, uLightmapTex, sLightmap, in.uv + float2(-2.0f * d.x,  0.0f),       linFlag, hasLm), thr, knee);
    float3 e  = soft_threshold(sample_lit_hdr(uSceneTex, sScene, uLightmapTex, sLightmap, in.uv,                                      linFlag, hasLm), thr, knee);
    float3 f  = soft_threshold(sample_lit_hdr(uSceneTex, sScene, uLightmapTex, sLightmap, in.uv + float2( 2.0f * d.x,  0.0f),       linFlag, hasLm), thr, knee);
    float3 g  = soft_threshold(sample_lit_hdr(uSceneTex, sScene, uLightmapTex, sLightmap, in.uv + float2(-2.0f * d.x, -2.0f * d.y), linFlag, hasLm), thr, knee);
    float3 h  = soft_threshold(sample_lit_hdr(uSceneTex, sScene, uLightmapTex, sLightmap, in.uv + float2( 0.0f,       -2.0f * d.y), linFlag, hasLm), thr, knee);
    float3 i  = soft_threshold(sample_lit_hdr(uSceneTex, sScene, uLightmapTex, sLightmap, in.uv + float2( 2.0f * d.x, -2.0f * d.y), linFlag, hasLm), thr, knee);
    float3 j  = soft_threshold(sample_lit_hdr(uSceneTex, sScene, uLightmapTex, sLightmap, in.uv + float2(-d.x,  d.y), linFlag, hasLm), thr, knee);
    float3 k  = soft_threshold(sample_lit_hdr(uSceneTex, sScene, uLightmapTex, sLightmap, in.uv + float2( d.x,  d.y), linFlag, hasLm), thr, knee);
    float3 l  = soft_threshold(sample_lit_hdr(uSceneTex, sScene, uLightmapTex, sLightmap, in.uv + float2(-d.x, -d.y), linFlag, hasLm), thr, knee);
    float3 m  = soft_threshold(sample_lit_hdr(uSceneTex, sScene, uLightmapTex, sLightmap, in.uv + float2( d.x, -d.y), linFlag, hasLm), thr, knee);

    float3 g0 = (j + k + l + m) * 0.25f;
    float3 g1 = (a + b + d0 + e) * 0.25f;
    float3 g2 = (b + c + e + f) * 0.25f;
    float3 g3 = (d0 + e + g + h) * 0.25f;
    float3 g4 = (e + f + h + i) * 0.25f;

    float w0 = 0.5f   * karis_weight(g0);
    float w1 = 0.125f * karis_weight(g1);
    float w2 = 0.125f * karis_weight(g2);
    float w3 = 0.125f * karis_weight(g3);
    float w4 = 0.125f * karis_weight(g4);

    float3 outCol = (g0 * w0 + g1 * w1 + g2 * w2 + g3 * w3 + g4 * w4) /
                    max(w0 + w1 + w2 + w3 + w4, 1e-5f);
    return float4(sanitize_hdr(outCol), 1.0f);
}

struct BloomStepUniforms
{
    float4 uTexelAndRadius; // xy = texelSize, z = filterRadius, w = reserved
};

fragment float4 fs_bloom_downsample(
    FullscreenVSOut in [[stage_in]],
    constant BloomStepUniforms &u [[buffer(0)]],
    texture2d<float> uSrcTex [[texture(0)]],
    sampler sSrc [[sampler(0)]])
{
    float2 d = u.uTexelAndRadius.xy;
    float3 a  = uSrcTex.sample(sSrc, in.uv + float2(-2.0f * d.x,  2.0f * d.y)).rgb;
    float3 b  = uSrcTex.sample(sSrc, in.uv + float2( 0.0f,        2.0f * d.y)).rgb;
    float3 c  = uSrcTex.sample(sSrc, in.uv + float2( 2.0f * d.x,  2.0f * d.y)).rgb;
    float3 d0 = uSrcTex.sample(sSrc, in.uv + float2(-2.0f * d.x,  0.0f)).rgb;
    float3 e  = uSrcTex.sample(sSrc, in.uv).rgb;
    float3 f  = uSrcTex.sample(sSrc, in.uv + float2( 2.0f * d.x,  0.0f)).rgb;
    float3 g  = uSrcTex.sample(sSrc, in.uv + float2(-2.0f * d.x, -2.0f * d.y)).rgb;
    float3 h  = uSrcTex.sample(sSrc, in.uv + float2( 0.0f,       -2.0f * d.y)).rgb;
    float3 i  = uSrcTex.sample(sSrc, in.uv + float2( 2.0f * d.x, -2.0f * d.y)).rgb;
    float3 j  = uSrcTex.sample(sSrc, in.uv + float2(-d.x,  d.y)).rgb;
    float3 k  = uSrcTex.sample(sSrc, in.uv + float2( d.x,  d.y)).rgb;
    float3 l  = uSrcTex.sample(sSrc, in.uv + float2(-d.x, -d.y)).rgb;
    float3 m  = uSrcTex.sample(sSrc, in.uv + float2( d.x, -d.y)).rgb;

    float3 res = e * 0.125f;
    res += (a + c + g + i) * 0.03125f;
    res += (b + d0 + f + h) * 0.0625f;
    res += (j + k + l + m) * 0.125f;
    return float4(sanitize_hdr(res), 1.0f);
}

fragment float4 fs_bloom_upsample(
    FullscreenVSOut in [[stage_in]],
    constant BloomStepUniforms &u [[buffer(0)]],
    texture2d<float> uSrcTex [[texture(0)]],
    sampler sSrc [[sampler(0)]])
{
    float2 d = u.uTexelAndRadius.xy * u.uTexelAndRadius.z;
    float3 a  = uSrcTex.sample(sSrc, in.uv + float2(-d.x,  d.y)).rgb;
    float3 b  = uSrcTex.sample(sSrc, in.uv + float2( 0.0f,  d.y)).rgb;
    float3 c  = uSrcTex.sample(sSrc, in.uv + float2( d.x,  d.y)).rgb;
    float3 d0 = uSrcTex.sample(sSrc, in.uv + float2(-d.x,  0.0f)).rgb;
    float3 e  = uSrcTex.sample(sSrc, in.uv).rgb;
    float3 f  = uSrcTex.sample(sSrc, in.uv + float2( d.x,  0.0f)).rgb;
    float3 g  = uSrcTex.sample(sSrc, in.uv + float2(-d.x, -d.y)).rgb;
    float3 h  = uSrcTex.sample(sSrc, in.uv + float2( 0.0f, -d.y)).rgb;
    float3 i  = uSrcTex.sample(sSrc, in.uv + float2( d.x, -d.y)).rgb;
    float3 tent = e * 4.0f + (b + d0 + f + h) * 2.0f + (a + c + g + i);
    return float4(sanitize_hdr(tent * (1.0f / 16.0f)), 1.0f);
}

struct TonemapCompositeUniforms
{
    float4 uCompositeFlags; // x=hasLightmap, y=bloomIntensity, z=ghostStrength, w=sceneIsLinear
    float4 uGradeParams;    // x=exposure, y=saturation, z=vignette, w=float(visualPreset)
};

static inline float3 aces_film(float3 x)
{
    const float a = 2.51f;
    const float b = 0.03f;
    const float c = 2.43f;
    const float d = 0.59f;
    const float e = 0.14f;
    return clamp((x * (a * x + b)) / (x * (c * x + d) + e), 0.0f, 1.0f);
}

fragment float4 fs_tonemap_composite(
    FullscreenVSOut in [[stage_in]],
    constant TonemapCompositeUniforms &u [[buffer(0)]],
    texture2d<float> uSceneTex [[texture(0)]],
    sampler sScene [[sampler(0)]],
    texture2d<float> uLightmapTex [[texture(1)]],
    sampler sLightmap [[sampler(1)]],
    texture2d<float> uBloomTex [[texture(2)]],
    sampler sBloom [[sampler(2)]])
{
    float3 raw = sanitize_hdr(uSceneTex.sample(sScene, in.uv).rgb);
    float3 linearLit = (u.uCompositeFlags.w > 0.5f) ? raw : decode_scene_hdr(raw);
    if (u.uCompositeFlags.x > 0.5f)
    {
        float3 lm = clamp(sanitize_hdr(uLightmapTex.sample(sLightmap, in.uv).rgb), float3(0.0f), float3(64.0f));
        linearLit *= lm;
    }

    float3 hdr = linearLit;
    if (u.uCompositeFlags.y > 0.0001f)
    {
        float3 bloom = sanitize_hdr(uBloomTex.sample(sBloom, in.uv).rgb);
        hdr += bloom * u.uCompositeFlags.y;
    }

    float3 mapped = aces_film(sanitize_hdr(hdr * u.uGradeParams.x));
    float3 graded = mapped;
    int visualPreset = int(u.uGradeParams.w + 0.5f);
    if (visualPreset == 2)
    {
        // Gothic_Chiaroscuro (Diablo IV / PoE2)
        float mappedLuma = dot(mapped, float3(0.2126f, 0.7152f, 0.0722f));
        float midShadowWeight = smoothstep(0.02f, 0.22f, mappedLuma)
                              * (1.0f - smoothstep(0.25f, 0.65f, mappedLuma));
        float3 curved = mix(mapped, pow(max(mapped, float3(0.0f)), float3(1.06f)), midShadowWeight);
        float luma = dot(curved, float3(0.2126f, 0.7152f, 0.0722f));
        float hiMask = smoothstep(0.35f, 0.94f, luma);
        float shMask = 1.0f - smoothstep(0.0f, 0.42f, luma);
        float sat = mix(u.uGradeParams.y, 1.02f, hiMask * 0.65f);
        graded = mix(float3(luma), curved, sat);
        float3 shadowTint = mix(float3(1.0f), float3(0.93f, 0.96f, 1.05f), shMask);
        float3 highlightTint = mix(float3(1.0f), float3(1.07f, 0.97f, 0.89f), hiMask);
        graded *= shadowTint * highlightTint;
    }
    else
    {
        // HD2D_Diorama (Octopath Traveler II / Final Fantasy Resonance)
        float luma = dot(mapped, float3(0.2126f, 0.7152f, 0.0722f));
        graded = mix(float3(luma), mapped, u.uGradeParams.y);
        float hiMask = smoothstep(0.32f, 0.92f, luma);
        float shMask = smoothstep(0.002f, 0.03f, luma) * (1.0f - smoothstep(0.06f, 0.36f, luma));
        float3 warmGain = mix(float3(1.0f), float3(1.06f, 1.01f, 0.93f), hiMask);
        graded = graded * warmGain + float3(0.004f, 0.007f, 0.016f) * shMask;
    }

    float2 centered = in.uv * 2.0f - 1.0f;
    float vig = 1.0f - clamp(dot(centered, centered) * 0.5f, 0.0f, 1.0f) * u.uGradeParams.z;
    graded = sanitize_ldr(graded * vig);
    float3 srgbOut = pow(graded, float3(1.0f / 2.2f));

    if (u.uCompositeFlags.z > 0.001f)
    {
        float gluma = dot(srgbOut, float3(0.2126f, 0.7152f, 0.0722f));
        float3 ghost = float3(gluma) * float3(0.86f, 0.90f, 0.96f);
        srgbOut = mix(srgbOut, ghost, clamp(u.uCompositeFlags.z, 0.0f, 1.0f));
    }

    return float4(sanitize_ldr(srgbOut), 1.0f);
}

// ===========================================================================
// 3. MOD-014: Crisp Pixel-Art Upscaling (Nearest, Sharp-Bilinear, MMpx)
// ===========================================================================

struct UpscaleUniforms
{
    float4 uSrcAndEq; // xy = srcSize, z = mmpxEqEps, w = reserved
    float4 uDstRect;  // xy = dstOrigin, zw = dstSize
};

fragment float4 fs_upscale_nearest(
    FullscreenVSOut in [[stage_in]],
    constant UpscaleUniforms &u [[buffer(0)]],
    texture2d<float> uSrcTex [[texture(0)]],
    sampler sSrc [[sampler(0)]])
{
    (void)sSrc;
    float2 safeSrc = max(u.uSrcAndEq.xy, float2(1.0f));
    int2 maxCoord = max(int2(safeSrc) - int2(1), int2(0));
    int2 coord = clamp(int2(floor(in.uv * safeSrc)), int2(0), maxCoord);
    float3 col = sanitize_ldr(uSrcTex.read(uint2(coord), 0).rgb);
    return float4(col, 1.0f);
}

fragment float4 fs_upscale_sharp_bilinear(
    FullscreenVSOut in [[stage_in]],
    constant UpscaleUniforms &u [[buffer(0)]],
    texture2d<float> uSrcTex [[texture(0)]],
    sampler sSrc [[sampler(0)]])
{
    float2 safeSrc = max(u.uSrcAndEq.xy, float2(1.0f));
    float2 safeDst = max(u.uDstRect.zw, float2(1.0f));
    float2 scale = max(safeDst / safeSrc, float2(1.0f));
    // Soften the texel-edge transition width slightly (0.70x) so exact 2x Retina
    // gains gentle anti-aliased pixel borders instead of collapsing identically to Nearest,
    // while keeping crisp pixel interiors and shimmer-free fractional zoom.
    float2 sharpScale = max(scale * 0.70f, float2(1.0f));
    float2 texelPos = in.uv * safeSrc;
    float2 p = texelPos - float2(0.5f);
    float2 base = floor(p);
    float2 f = p - base;
    float2 w = clamp((f - float2(0.5f)) * sharpScale + float2(0.5f), float2(0.0f), float2(1.0f));
    float2 halfTexel = float2(0.5f) / safeSrc;
    float2 uv = clamp((base + float2(0.5f) + w) / safeSrc, halfTexel, float2(1.0f) - halfTexel);
    float3 col = sanitize_ldr(uSrcTex.sample(sSrc, uv).rgb);
    return float4(col, 1.0f);
}

static inline float3 mmpx_fetch(texture2d<float> tex, int2 coord, int2 maxCoord)
{
    int2 c = clamp(coord, int2(0), maxCoord);
    return sanitize_ldr(tex.read(uint2(c), 0).rgb);
}

static inline float mmpx_luma(float3 c)
{
    return dot(c, float3(0.299f, 0.587f, 0.114f));
}

static inline bool mmpx_eq(float3 a, float3 b, float eps)
{
    float3 d = abs(a - b);
    return (d.x <= eps) && (d.y <= eps) && (d.z <= eps);
}

static inline bool mmpx_any_eq3(float3 v, float3 a, float3 b, float3 c, float eps)
{
    return mmpx_eq(v, a, eps) || mmpx_eq(v, b, eps) || mmpx_eq(v, c, eps);
}

static inline bool mmpx_all_eq2(float3 v, float3 a, float3 b, float eps)
{
    return mmpx_eq(v, a, eps) && mmpx_eq(v, b, eps);
}

static inline bool mmpx_all_eq3(float3 v, float3 a, float3 b, float3 c, float eps)
{
    return mmpx_eq(v, a, eps) && mmpx_eq(v, b, eps) && mmpx_eq(v, c, eps);
}

static inline bool mmpx_all_eq4(float3 v, float3 a, float3 b, float3 c, float3 d, float eps)
{
    return mmpx_eq(v, a, eps) && mmpx_eq(v, b, eps) && mmpx_eq(v, c, eps) && mmpx_eq(v, d, eps);
}

static inline bool mmpx_none_eq2(float3 v, float3 a, float3 b, float eps)
{
    return !mmpx_eq(v, a, eps) && !mmpx_eq(v, b, eps);
}

static inline bool mmpx_none_eq4(float3 v, float3 a, float3 b, float3 c, float3 d, float eps)
{
    return !mmpx_eq(v, a, eps) && !mmpx_eq(v, b, eps) && !mmpx_eq(v, c, eps) && !mmpx_eq(v, d, eps);
}

static inline float mmpx_pbr_dist(float3 a, float3 b)
{
    float3 d = a - b;
    float dl = dot(d, float3(0.299f, 0.587f, 0.114f));
    return sqrt(dl * dl * 4.0f + dot(d, d));
}

static inline float3 mmpx_pbr_corner(float3 E, float3 X, float3 Y, float3 Opp1, float3 Opp2)
{
    float dXY = mmpx_pbr_dist(X, Y);
    float dE = min(mmpx_pbr_dist(E, X), mmpx_pbr_dist(E, Y));
    float dOpp = min(mmpx_pbr_dist(X, Opp1), mmpx_pbr_dist(Y, Opp2));
    float denom = max(dE, 0.012f);
    float dom = clamp((dE - dXY * 1.15f) / denom, 0.0f, 1.0f);
    float opp = clamp((dOpp - dXY * 0.90f) / denom, 0.0f, 1.0f);
    float w = dom * opp;
    w = w * w * (3.0f - 2.0f * w);
    return mix(E, 0.5f * (X + Y), w);
}

fragment float4 fs_upscale_mmpx(
    FullscreenVSOut in [[stage_in]],
    constant UpscaleUniforms &u [[buffer(0)]],
    texture2d<float> uSrcTex [[texture(0)]],
    sampler sSrc [[sampler(0)]])
{
    (void)sSrc;
    float2 safeSrc = max(u.uSrcAndEq.xy, float2(1.0f));
    float2 safeDst = max(u.uDstRect.zw, float2(1.0f));
    float eps = u.uSrcAndEq.z;
    int2 maxCoord = max(int2(safeSrc) - int2(1), int2(0));
    float2 texelPos = in.uv * safeSrc;
    int2 c = clamp(int2(floor(texelPos)), int2(0), maxCoord);
    float2 sub = clamp(texelPos - float2(c), float2(0.0f), float2(1.0f));

    // Metal textures have Y=0 at TOP: top row (A,B,C) is y-1, bottom row (G,H,I) is y+1.
    float3 E = mmpx_fetch(uSrcTex, c, maxCoord);
    float3 B = mmpx_fetch(uSrcTex, c + int2( 0, -1), maxCoord);
    float3 D = mmpx_fetch(uSrcTex, c + int2(-1,  0), maxCoord);
    float3 F = mmpx_fetch(uSrcTex, c + int2( 1,  0), maxCoord);
    float3 H = mmpx_fetch(uSrcTex, c + int2( 0,  1), maxCoord);

    // PBR-aware perceptual diagonal corner bevel reconstruction before classic exact MMpx rules.
    float3 J = mmpx_pbr_corner(E, D, B, H, F);
    float3 K = mmpx_pbr_corner(E, B, F, D, H);
    float3 L = mmpx_pbr_corner(E, H, D, F, B);
    float3 M = mmpx_pbr_corner(E, F, H, B, D);

    if (!(mmpx_eq(B, E, eps) && mmpx_eq(D, E, eps) && mmpx_eq(F, E, eps) && mmpx_eq(H, E, eps)))
    {
        float3 A = mmpx_fetch(uSrcTex, c + int2(-1, -1), maxCoord);
        float3 C = mmpx_fetch(uSrcTex, c + int2( 1, -1), maxCoord);
        float3 G = mmpx_fetch(uSrcTex, c + int2(-1,  1), maxCoord);
        float3 I = mmpx_fetch(uSrcTex, c + int2( 1,  1), maxCoord);
        float3 P = mmpx_fetch(uSrcTex, c + int2( 0, -2), maxCoord);
        float3 Q = mmpx_fetch(uSrcTex, c + int2(-2,  0), maxCoord);
        float3 R = mmpx_fetch(uSrcTex, c + int2( 2,  0), maxCoord);
        float3 S = mmpx_fetch(uSrcTex, c + int2( 0,  2), maxCoord);

        float Bl = mmpx_luma(B);
        float Dl = mmpx_luma(D);
        float El = mmpx_luma(E);
        float Fl = mmpx_luma(F);
        float Hl = mmpx_luma(H);

        // 1:1 slope rules
        if (mmpx_eq(D, B, eps) && !mmpx_eq(D, H, eps) && !mmpx_eq(D, F, eps))
        {
            if ((El >= Dl || mmpx_eq(E, A, eps)) && mmpx_any_eq3(E, A, C, G, eps) &&
                ((El < Dl) || !mmpx_eq(A, D, eps) || !mmpx_eq(E, P, eps) || !mmpx_eq(E, Q, eps)))
            {
                J = D;
            }
        }
        if (mmpx_eq(B, F, eps) && !mmpx_eq(B, D, eps) && !mmpx_eq(B, H, eps))
        {
            if ((El >= Bl || mmpx_eq(E, C, eps)) && mmpx_any_eq3(E, A, C, I, eps) &&
                ((El < Bl) || !mmpx_eq(C, B, eps) || !mmpx_eq(E, P, eps) || !mmpx_eq(E, R, eps)))
            {
                K = B;
            }
        }
        if (mmpx_eq(H, D, eps) && !mmpx_eq(H, F, eps) && !mmpx_eq(H, B, eps))
        {
            if ((El >= Hl || mmpx_eq(E, G, eps)) && mmpx_any_eq3(E, A, G, I, eps) &&
                ((El < Hl) || !mmpx_eq(G, H, eps) || !mmpx_eq(E, S, eps) || !mmpx_eq(E, Q, eps)))
            {
                L = H;
            }
        }
        if (mmpx_eq(F, H, eps) && !mmpx_eq(F, B, eps) && !mmpx_eq(F, D, eps))
        {
            if ((El >= Fl || mmpx_eq(E, I, eps)) && mmpx_any_eq3(E, C, G, I, eps) &&
                ((El < Fl) || !mmpx_eq(I, H, eps) || !mmpx_eq(E, R, eps) || !mmpx_eq(E, S, eps)))
            {
                M = F;
            }
        }

        // Intersection rules
        if (!mmpx_eq(E, F, eps) && mmpx_all_eq4(E, C, I, D, Q, eps) && mmpx_all_eq2(F, B, H, eps) &&
            !mmpx_eq(F, mmpx_fetch(uSrcTex, c + int2(3, 0), maxCoord), eps))
        {
            K = F;
            M = F;
        }
        if (!mmpx_eq(E, D, eps) && mmpx_all_eq4(E, A, G, F, R, eps) && mmpx_all_eq2(D, B, H, eps) &&
            !mmpx_eq(D, mmpx_fetch(uSrcTex, c + int2(-3, 0), maxCoord), eps))
        {
            J = D;
            L = D;
        }
        if (!mmpx_eq(E, H, eps) && mmpx_all_eq4(E, G, I, B, P, eps) && mmpx_all_eq2(H, D, F, eps) &&
            !mmpx_eq(H, mmpx_fetch(uSrcTex, c + int2(0, 3), maxCoord), eps))
        {
            L = H;
            M = H;
        }
        if (!mmpx_eq(E, B, eps) && mmpx_all_eq4(E, A, C, H, S, eps) && mmpx_all_eq2(B, D, F, eps) &&
            !mmpx_eq(B, mmpx_fetch(uSrcTex, c + int2(0, -3), maxCoord), eps))
        {
            J = B;
            K = B;
        }
        if (Bl < El && mmpx_all_eq4(E, G, H, I, S, eps) && mmpx_none_eq4(E, A, D, C, F, eps))
        {
            J = B;
            K = B;
        }
        if (Hl < El && mmpx_all_eq4(E, A, B, C, P, eps) && mmpx_none_eq4(E, D, G, I, F, eps))
        {
            L = H;
            M = H;
        }
        if (Fl < El && mmpx_all_eq4(E, A, D, G, Q, eps) && mmpx_none_eq4(E, B, C, I, H, eps))
        {
            K = F;
            M = F;
        }
        if (Dl < El && mmpx_all_eq4(E, C, F, I, R, eps) && mmpx_none_eq4(E, B, A, G, H, eps))
        {
            J = D;
            L = D;
        }

        // 2:1 slope rules
        if (!mmpx_eq(H, B, eps))
        {
            if (!mmpx_eq(H, A, eps) && !mmpx_eq(H, E, eps) && !mmpx_eq(H, C, eps))
            {
                if (mmpx_all_eq3(H, G, F, R, eps) &&
                    mmpx_none_eq2(H, D, mmpx_fetch(uSrcTex, c + int2(2, 1), maxCoord), eps))
                {
                    L = M;
                }
                if (mmpx_all_eq3(H, I, D, Q, eps) &&
                    mmpx_none_eq2(H, F, mmpx_fetch(uSrcTex, c + int2(-2, 1), maxCoord), eps))
                {
                    M = L;
                }
            }
            if (!mmpx_eq(B, I, eps) && !mmpx_eq(B, G, eps) && !mmpx_eq(B, E, eps))
            {
                if (mmpx_all_eq3(B, A, F, R, eps) &&
                    mmpx_none_eq2(B, D, mmpx_fetch(uSrcTex, c + int2(2, -1), maxCoord), eps))
                {
                    J = K;
                }
                if (mmpx_all_eq3(B, C, D, Q, eps) &&
                    mmpx_none_eq2(B, F, mmpx_fetch(uSrcTex, c + int2(-2, -1), maxCoord), eps))
                {
                    K = J;
                }
            }
        }
        if (!mmpx_eq(F, D, eps))
        {
            if (!mmpx_eq(D, I, eps) && !mmpx_eq(D, E, eps) && !mmpx_eq(D, C, eps))
            {
                if (mmpx_all_eq3(D, A, H, S, eps) &&
                    mmpx_none_eq2(D, B, mmpx_fetch(uSrcTex, c + int2(-1, 2), maxCoord), eps))
                {
                    J = L;
                }
                if (mmpx_all_eq3(D, G, B, P, eps) &&
                    mmpx_none_eq2(D, H, mmpx_fetch(uSrcTex, c + int2(-1, -2), maxCoord), eps))
                {
                    L = J;
                }
            }
            if (!mmpx_eq(F, E, eps) && !mmpx_eq(F, A, eps) && !mmpx_eq(F, G, eps))
            {
                if (mmpx_all_eq3(F, C, H, S, eps) &&
                    mmpx_none_eq2(F, B, mmpx_fetch(uSrcTex, c + int2(1, 2), maxCoord), eps))
                {
                    K = M;
                }
                if (mmpx_all_eq3(F, I, B, P, eps) &&
                    mmpx_none_eq2(F, H, mmpx_fetch(uSrcTex, c + int2(1, -2), maxCoord), eps))
                {
                    M = K;
                }
            }
        }
    }

    // Sub-quadrant resolve (Metal Y=0 at top: sub.y < 0.5 selects top J/K, sub.y > 0.5 selects bottom L/M)
    float2 scale2x = max(safeDst / (safeSrc * 2.0f), float2(1.0f));
    float2 blend = clamp((sub * 2.0f - float2(1.0f)) * scale2x + float2(0.5f), float2(0.0f), float2(1.0f));
    float3 top = mix(J, K, blend.x);
    float3 bot = mix(L, M, blend.x);
    float3 col = sanitize_ldr(mix(top, bot, blend.y));
    return float4(col, 1.0f);
}
