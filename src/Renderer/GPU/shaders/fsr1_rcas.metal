// SPDX-License-Identifier: AGPL-3.0-or-later
// Offline-compiled Metal 3.0 Compute & Composite Shaders for MOD-043 / ADR-006 Option B:
//   1. fsr1_rcas_cs      : AMD FidelityFX FSR 1.0 Robust Contrast-Adaptive Sharpening
//                          (5-tap cross filter with noise/clipping guard and mandatory
//                          ADR-006 §3 #1 conservative sharpness clamping <= 0.50).
//   2. vs_tierb_bg_blit /
//      fs_tierb_bg_blit  : Depth-tested (z=1.0, LESS_OR_EQUAL) fullscreen background
//                          composite that writes the upscaled 3D PBR diorama behind
//                          un-jittered output-resolution upright 2D/HD sprites in
//                          sceneFb (ADR-006 §2.3 / RSK-12).
//
// SDL_GPU Metal Resource-Slot Contract (verified against SDL_gpu_metal.m):
//   fsr1_rcas_cs:
//     num_uniform_buffers = 1            -> [[buffer(0)]] Fsr1RcasUniforms
//     num_samplers = 1                   -> [[texture(0)]] srcColor + [[sampler(0)]] linearSampler
//     num_readwrite_storage_textures = 1 -> [[texture(1)]] outRcasColor (write)
//   vs_tierb_bg_blit:
//     num_uniform_buffers = 0, num_samplers = 0 (procedural fullscreen triangle at z=1.0)
//   fs_tierb_bg_blit:
//     num_uniform_buffers = 1            -> [[buffer(0)]] TierBBlitUniforms
//     num_samplers = 2                   -> [[texture(0)]] uDioramaTex + [[sampler(0)]] sDiorama
//                                           [[texture(1)]] uLightmapTex + [[sampler(1)]] sLightmap

#include <metal_stdlib>
using namespace metal;

constant float kFsrRcasLimit = 0.1875f; // AMD FSR 1.0 RCAS negative-lobe safety limit (3/16)

struct Fsr1RcasUniforms
{
    float4 sizeAndInv;  // xy = (outputW, outputH), zw = (1/outputW, 1/outputH)
    float4 rcasParams;  // x = clampedSharpness [0..0.50], y = inputIsHdrLinear, z = enableNoiseGuard, w = reserved
};

struct TierBBlitUniforms
{
    float4 encodeParams; // x = encodeGammaInv22, y = exposureScale, z = compensateLightmap, w = reserved
};

static inline float sanitize_f(float v, float lo, float hi)
{
    const float clean = (isnan(v) || isinf(v)) ? 0.0f : v;
    return clamp(clean, lo, hi);
}

static inline float3 sanitize_color(float3 c, bool isHdr)
{
    const float hi = isHdr ? 65504.0f : 1.0f;
    return float3(sanitize_f(c.x, 0.0f, hi), sanitize_f(c.y, 0.0f, hi), sanitize_f(c.z, 0.0f, hi));
}

static inline float3 to_perceptual(float3 c, bool isHdr)
{
    const float3 clean = sanitize_color(c, isHdr);
    if (!isHdr)
    {
        return clean;
    }
    const float m = max(clean.r, max(clean.g, clean.b));
    return clean / (1.0f + m);
}

static inline float3 from_perceptual(float3 p, bool isHdr)
{
    const float3 clamped = clamp(p, float3(0.0f), float3(isHdr ? 0.9999f : 1.0f));
    if (!isHdr)
    {
        return clamped;
    }
    const float m = max(clamped.r, max(clamped.g, clamped.b));
    return sanitize_color(clamped / max(1.0f - m, 1e-4f), true);
}

static inline float4 sample_rcas_texel(
    texture2d<float, access::sample> tex,
    sampler smp,
    float2 coordPx,
    float2 invSize,
    float2 maxPx,
    bool isHdr)
{
    const float2 clampedPx = clamp(coordPx, float2(0.0f), maxPx);
    const float2 uv = (clampedPx + float2(0.5f)) * invSize;
    const float4 raw = tex.sample(smp, uv, level(0.0f));
    return float4(to_perceptual(raw.rgb, isHdr), sanitize_f(raw.a, 0.0f, 1.0f));
}

// ===========================================================================
// 1. AMD FidelityFX FSR 1.0 RCAS (5-Tap Cross + Noise Guard + Conservative Clamp)
// ===========================================================================
kernel void fsr1_rcas_cs(
    uint2 gid [[thread_position_in_grid]],
    constant Fsr1RcasUniforms &u [[buffer(0)]],
    texture2d<float, access::sample> srcColor [[texture(0)]],
    sampler linearSampler [[sampler(0)]],
    texture2d<float, access::write> outRcasColor [[texture(1)]])
{
    const uint outW = uint(u.sizeAndInv.x + 0.5f);
    const uint outH = uint(u.sizeAndInv.y + 0.5f);
    if (gid.x >= outW || gid.y >= outH)
    {
        return;
    }

    const bool isHdr = (u.rcasParams.y > 0.5f);
    const float2 invSize = u.sizeAndInv.zw;
    const float2 maxPx = float2(float(outW) - 1.0f, float(outH) - 1.0f);
    const float2 centerPx = float2(gid);

    // 5-tap cross neighborhood:
    //       b
    //     d e f
    //       h
    const float4 cE = sample_rcas_texel(srcColor, linearSampler, centerPx, invSize, maxPx, isHdr);
    const float clampedSharp = clamp(u.rcasParams.x, 0.0f, 0.50f);
    if (clampedSharp <= 1e-4f)
    {
        outRcasColor.write(float4(from_perceptual(cE.rgb, isHdr), cE.a), gid);
        return;
    }

    const float3 b = sample_rcas_texel(srcColor, linearSampler, centerPx + float2( 0.0f, -1.0f), invSize, maxPx, isHdr).rgb;
    const float3 d = sample_rcas_texel(srcColor, linearSampler, centerPx + float2(-1.0f,  0.0f), invSize, maxPx, isHdr).rgb;
    const float3 e = cE.rgb;
    const float3 f = sample_rcas_texel(srcColor, linearSampler, centerPx + float2( 1.0f,  0.0f), invSize, maxPx, isHdr).rgb;
    const float3 h = sample_rcas_texel(srcColor, linearSampler, centerPx + float2( 0.0f,  1.0f), invSize, maxPx, isHdr).rgb;

    // FSR perceptual luma for noise detection guard.
    const float bL = b.b * 0.5f + (b.r * 0.5f + b.g);
    const float dL = d.b * 0.5f + (d.r * 0.5f + d.g);
    const float eL = e.b * 0.5f + (e.r * 0.5f + e.g);
    const float fL = f.b * 0.5f + (f.r * 0.5f + f.g);
    const float hL = h.b * 0.5f + (h.r * 0.5f + h.g);

    float noiseDamp = 1.0f;
    if (u.rcasParams.z > 0.5f)
    {
        float nz = 0.25f * (bL + dL + fL + hL) - eL;
        const float maxL5 = max(max(bL, dL), max(eL, max(fL, hL)));
        const float minL5 = min(min(bL, dL), min(eL, min(fL, hL)));
        nz = clamp(abs(nz) / max(maxL5 - minL5, 1e-4f), 0.0f, 1.0f);
        noiseDamp = -0.5f * nz + 1.0f;
    }

    // Per-channel min/max including center pixel e per AMD FSR 1.0 RCAS specification:
    // min(mn4, e) prevents negative ringing on dark centers; max(mx4, e) prevents HDR
    // firefly blow-up near from_perceptual's 1/(1-m) pole.
    const float3 mn4 = min(min(b, d), min(f, h));
    const float3 mx4 = max(max(b, d), max(f, h));
    const float3 mn5 = min(mn4, e);
    const float3 mx5 = max(mx4, e);
    const float3 peakC = float3(isHdr ? 0.999f : 1.0f);

    const float3 hitMin = mn5 / max(4.0f * mx4, float3(1e-4f));
    const float3 hitMax = (peakC - mx5) / min(4.0f * mn4 - 4.0f * peakC, float3(-1e-4f));
    const float3 lobeRGB = max(-hitMin, hitMax);

    // Conservative ADR-006 §3 #1 lobe cap prevents diagonal ringing on isometric bevels.
    // On HDR linear input, keep clampedSharp [0..0.50] linearly scaled for firefly safety near
    // from_perceptual's 1/(1-m) pole; on post-tonemap SDR input (no HDR pole), map [0..0.50] onto
    // AMD FidelityFX FSR 1.0's perceptual sharpening range [0..0.92] inside the strict -3/16 lobe cap.
    const float maxLobe = max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b));
    const float effSharp = isHdr ? clampedSharp : min(clampedSharp * 1.85f, 0.92f);
    const float lobe = max(-kFsrRcasLimit, min(maxLobe, 0.0f)) * effSharp * noiseDamp;

    const float rcpL = 1.0f / max(4.0f * lobe + 1.0f, 1e-4f);
    const float3 pSharpened = (e + lobe * (b + d + f + h)) * rcpL;
    const float3 pSafe = clamp(pSharpened, float3(0.0f), peakC);

    outRcasColor.write(float4(from_perceptual(pSafe, isHdr), cE.a), gid);
}

// ===========================================================================
// 2. Depth-Tested Tier B Diorama Background Composite Behind Upright Sprites
// ===========================================================================
struct TierBBlitVSOut
{
    float4 position [[position]];
    float2 uv;
};

vertex TierBBlitVSOut vs_tierb_bg_blit(uint vid [[vertex_id]])
{
    TierBBlitVSOut out;
    const float2 uv = float2((vid == 1u) ? 2.0f : 0.0f, (vid == 2u) ? 2.0f : 0.0f);
    out.uv = uv;
    // Place at far plane z = 1.0 so LESS_OR_EQUAL depth test passes ONLY where
    // no un-jittered output-res upright 2D sprite wrote depth < 1.0.
    out.position = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 1.0f, 1.0f);
    return out;
}

fragment float4 fs_tierb_bg_blit(
    TierBBlitVSOut in [[stage_in]],
    constant TierBBlitUniforms &u [[buffer(0)]],
    texture2d<float> uDioramaTex [[texture(0)]],
    sampler sDiorama [[sampler(0)]],
    texture2d<float> uLightmapTex [[texture(1)]],
    sampler sLightmap [[sampler(1)]])
{
    float3 hdr = sanitize_color(uDioramaTex.sample(sDiorama, in.uv).rgb, true) *
                 max(u.encodeParams.y, 0.0f);
    // DeferredPbrLighting already evaluated ambient, sun shadows, merged torch/spell
    // point lights, and froxel fog. Pre-compensate against 2D uLightmapTex in RGBA16F
    // so fs_dof_lit_haze's `lin *= lm` restores exact 1:1 PBR diorama radiance while
    // Pass 1a/1c upright 2D sprites still receive normal 1x 2D lightmap illumination.
    if (u.encodeParams.z > 0.5f)
    {
        const float3 lm = clamp(
            sanitize_color(uLightmapTex.sample(sLightmap, in.uv).rgb, true),
            float3(1e-3f),
            float3(64.0f));
        hdr = sanitize_color(hdr / lm, true);
    }
    // sceneFb is decoded with pow(raw, 2.2) in fs_dof_lit_haze; encoding linear HDR
    // with pow(hdr, 1/2.2) preserves the exact linear HDR range > 1.0 for Karis bloom
    // while keeping upright 2D sRGB sprites in the identical gamma domain.
    const float3 outRgb =
        (u.encodeParams.x > 0.5f) ? pow(max(hdr, float3(0.0f)), float3(1.0f / 2.2f)) : hdr;
    return float4(sanitize_color(outRgb, true), 1.0f);
}
