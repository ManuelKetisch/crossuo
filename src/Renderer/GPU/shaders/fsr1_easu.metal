// SPDX-License-Identifier: AGPL-3.0-or-later
// Offline-compiled Metal 3.0 Compute Shaders for MOD-043 / ADR-006 Option B:
//   1. fsr1_pre_aa_cs : Mandatory ADR-006 §3 #1 Perceptual Pre-EASU Spatial AA
//                       (FXAA 3.11-style luma-contrast edge smoothing in reversible
//                       Karis/Reinhard perceptual space before upsampling).
//   2. fsr1_easu_cs   : AMD FidelityFX FSR 1.0 Edge-Adaptive Spatial Upsampling
//                       (12-tap cross-neighborhood directional elliptical Lanczos2-
//                       approximating filter with strict min4/max4 deringing clamp).
//
// SDL_GPU Metal Compute Resource-Slot Contract (verified against SDL_gpu_metal.m):
//   fsr1_pre_aa_cs & fsr1_easu_cs:
//     num_uniform_buffers = 1            -> [[buffer(0)]] Uniforms
//     num_samplers = 1                   -> [[texture(0)]] srcColor + [[sampler(0)]] linearSampler
//     num_readwrite_storage_textures = 1 -> [[texture(1)]] outColor (write)

#include <metal_stdlib>
using namespace metal;

struct Fsr1PreAAUniforms
{
    float4 sizeAndInv; // xy = (inputW, inputH), zw = (1/inputW, 1/inputH)
    float4 params;     // x = inputIsHdrLinear, y = edgeThreshold, z = edgeThresholdMin, w = subpixQuality
};

struct Fsr1EasuUniforms
{
    float4 con0;       // xy = input/output scale, zw = 0.5*(input/output) - 0.5
    float4 con1;       // xy = 1/inputSize, zw = (1, -1)/inputSize
    float4 con2;       // xy = (-1, 2)/inputSize, zw = (1, 2)/inputSize
    float4 con3;       // x = 0, y = 4/inputH, z = outputW, w = outputH
    float4 inputAndFlags; // xy = (inputW, inputH), z = inputIsHdrLinear, w = reserved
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

// Lossless reversible perceptual compression (Brian Karis / Reinhard max3):
// Maps HDR [0, +inf) smoothly into [0, 1) so FXAA & EASU never ring on specular/emissive spikes.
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

static inline float perceptual_luma(float3 p)
{
    // Rec.709 perceptual luma; matches FXAA & FSR green-weighted edge sensitivity.
    return dot(p, float3(0.2126f, 0.7152f, 0.0722f));
}

static inline float4 sample_perceptual_texel(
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
// 1. Mandatory ADR-006 §3 #1 Pre-EASU Perceptual Spatial AA (FXAA 3.11-style)
// ===========================================================================
kernel void fsr1_pre_aa_cs(
    uint2 gid [[thread_position_in_grid]],
    constant Fsr1PreAAUniforms &u [[buffer(0)]],
    texture2d<float, access::sample> srcColor [[texture(0)]],
    sampler linearSampler [[sampler(0)]],
    texture2d<float, access::write> outAAColor [[texture(1)]])
{
    const uint width = uint(u.sizeAndInv.x + 0.5f);
    const uint height = uint(u.sizeAndInv.y + 0.5f);
    if (gid.x >= width || gid.y >= height)
    {
        return;
    }

    const bool isHdr = (u.params.x > 0.5f);
    const float2 invSize = u.sizeAndInv.zw;
    const float2 maxPx = float2(float(width) - 1.0f, float(height) - 1.0f);
    const float2 centerPx = float2(gid);

    const float4 cM = sample_perceptual_texel(srcColor, linearSampler, centerPx, invSize, maxPx, isHdr);
    const float3 pN = sample_perceptual_texel(srcColor, linearSampler, centerPx + float2( 0.0f, -1.0f), invSize, maxPx, isHdr).rgb;
    const float3 pS = sample_perceptual_texel(srcColor, linearSampler, centerPx + float2( 0.0f,  1.0f), invSize, maxPx, isHdr).rgb;
    const float3 pW = sample_perceptual_texel(srcColor, linearSampler, centerPx + float2(-1.0f,  0.0f), invSize, maxPx, isHdr).rgb;
    const float3 pE = sample_perceptual_texel(srcColor, linearSampler, centerPx + float2( 1.0f,  0.0f), invSize, maxPx, isHdr).rgb;

    const float lM = perceptual_luma(cM.rgb);
    const float lN = perceptual_luma(pN);
    const float lS = perceptual_luma(pS);
    const float lW = perceptual_luma(pW);
    const float lE = perceptual_luma(pE);

    const float lMin = min(lM, min(min(lN, lS), min(lW, lE)));
    const float lMax = max(lM, max(max(lN, lS), max(lW, lE)));
    const float lRange = lMax - lMin;

    const float edgeThr = max(u.params.y, 0.0625f);
    const float edgeThrMin = max(u.params.z, 0.0312f);
    if (lRange < max(edgeThrMin, lMax * edgeThr))
    {
        outAAColor.write(float4(from_perceptual(cM.rgb, isHdr), cM.a), gid);
        return;
    }

    const float3 pNW = sample_perceptual_texel(srcColor, linearSampler, centerPx + float2(-1.0f, -1.0f), invSize, maxPx, isHdr).rgb;
    const float3 pNE = sample_perceptual_texel(srcColor, linearSampler, centerPx + float2( 1.0f, -1.0f), invSize, maxPx, isHdr).rgb;
    const float3 pSW = sample_perceptual_texel(srcColor, linearSampler, centerPx + float2(-1.0f,  1.0f), invSize, maxPx, isHdr).rgb;
    const float3 pSE = sample_perceptual_texel(srcColor, linearSampler, centerPx + float2( 1.0f,  1.0f), invSize, maxPx, isHdr).rgb;

    const float lNW = perceptual_luma(pNW);
    const float lNE = perceptual_luma(pNE);
    const float lSW = perceptual_luma(pSW);
    const float lSE = perceptual_luma(pSE);

    const float lNS = lN + lS;
    const float lWE = lW + lE;
    const float subpixRcpRange = 1.0f / max(lRange, 1e-5f);
    const float subpixNSWE = lNS + lWE;
    const float edgeHorz =
        abs(-2.0f * lW + lNW + lSW) +
        abs(-2.0f * lM + lN + lS) * 2.0f +
        abs(-2.0f * lE + lNE + lSE);
    const float edgeVert =
        abs(-2.0f * lN + lNW + lNE) +
        abs(-2.0f * lM + lW + lE) * 2.0f +
        abs(-2.0f * lS + lSW + lSE);
    const bool isHorizontal = (edgeHorz >= edgeVert);

    const float lPos = isHorizontal ? lS : lE;
    const float lNeg = isHorizontal ? lN : lW;
    const float gradPos = abs(lPos - lM);
    const float gradNeg = abs(lNeg - lM);
    const float stepSign = (gradPos >= gradNeg) ? 1.0f : -1.0f;

    // Subpixel aliasing factor (FXAA 3.11 smoothstep^2) blended conservatively so crisp
    // diorama textures stay detailed while 45-degree bevel edges smooth cleanly.
    const float lAvg = (2.0f * subpixNSWE + lNW + lNE + lSW + lSE) * (1.0f / 12.0f);
    const float subpixA = clamp(abs(lAvg - lM) * subpixRcpRange, 0.0f, 1.0f);
    const float subpixB = (-2.0f * subpixA + 3.0f) * subpixA * subpixA;
    const float subpixQuality = clamp(u.params.w, 0.25f, 0.75f);
    const float subpixOffset = subpixB * subpixB * subpixQuality;

    // Directional edge blend across the detected high-contrast boundary.
    const float2 uvCenter = (centerPx + float2(0.5f)) * invSize;
    const float2 stepUv = isHorizontal
        ? float2(0.0f, stepSign * invSize.y)
        : float2(stepSign * invSize.x, 0.0f);

    const float2 uvEdge = clamp(uvCenter + stepUv * (0.5f * subpixOffset + 0.18f * subpixB), float2(0.0f), float2(1.0f));
    const float3 pEdge = to_perceptual(srcColor.sample(linearSampler, uvEdge, level(0.0f)).rgb, isHdr);

    // Tangent-averaged pair reduces diagonal stair-stepping on 45-degree isometric edges.
    const float2 tangentUv = isHorizontal ? float2(invSize.x, 0.0f) : float2(0.0f, invSize.y);
    const float3 pTanA = to_perceptual(srcColor.sample(linearSampler, clamp(uvEdge - tangentUv * 0.5f, float2(0.0f), float2(1.0f)), level(0.0f)).rgb, isHdr);
    const float3 pTanB = to_perceptual(srcColor.sample(linearSampler, clamp(uvEdge + tangentUv * 0.5f, float2(0.0f), float2(1.0f)), level(0.0f)).rgb, isHdr);
    const float3 pFiltered = mix(pEdge, 0.5f * (pTanA + pTanB), 0.35f * subpixB);

    // Clamp result to local 3x3 perceptual envelope to guarantee zero overshoot.
    const float3 boxMin = min(cM.rgb, min(min(pN, pS), min(pW, pE)));
    const float3 boxMax = max(cM.rgb, max(max(pN, pS), max(pW, pE)));
    const float3 pOut = clamp(pFiltered, boxMin, boxMax);

    outAAColor.write(float4(from_perceptual(pOut, isHdr), cM.a), gid);
}

// ===========================================================================
// 2. AMD FidelityFX FSR 1.0 EASU (12-Tap Edge-Adaptive Spatial Upsampling)
// ===========================================================================
static inline void fsr_easu_set(
    thread float2 &dir,
    thread float &len,
    float2 pp,
    bool biS,
    bool biT,
    bool biU,
    bool biV,
    float lA,
    float lB,
    float lC,
    float lD,
    float lE)
{
    float w = 0.0f;
    if (biS) w = (1.0f - pp.x) * (1.0f - pp.y);
    if (biT) w = pp.x * (1.0f - pp.y);
    if (biU) w = (1.0f - pp.x) * pp.y;
    if (biV) w = pp.x * pp.y;

    float dc = lD - lC;
    float cb = lC - lB;
    float lenX = max(abs(dc), abs(cb));
    lenX = (lenX > 1e-5f) ? (1.0f / lenX) : 0.0f;
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = clamp(abs(dirX) * lenX, 0.0f, 1.0f);
    lenX *= lenX;
    len += lenX * w;

    float ec = lE - lC;
    float ca = lC - lA;
    float lenY = max(abs(ec), abs(ca));
    lenY = (lenY > 1e-5f) ? (1.0f / lenY) : 0.0f;
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = clamp(abs(dirY) * lenY, 0.0f, 1.0f);
    lenY *= lenY;
    len += lenY * w;
}

static inline void fsr_easu_tap(
    thread float3 &aC,
    thread float &aW,
    float2 off,
    float2 dir,
    float2 len,
    float lob,
    float clp,
    float3 c)
{
    // Rotate sample offset into local edge-aligned elliptical coordinates.
    float2 v;
    v.x = (off.x * dir.x) + (off.y * dir.y);
    v.y = (off.x * (-dir.y)) + (off.y * dir.x);
    v *= len;
    const float d2 = min(dot(v, v), clp);

    // AMD FSR 1.0 rational Lanczos2-approximating kernel:
    // (25/16 * (2/5 * x^2 - 1)^2 - 9/16) * (w * x^2 - 1)^2
    float wB = (2.0f / 5.0f) * d2 - 1.0f;
    float wA = lob * d2 - 1.0f;
    wB *= wB;
    wA *= wA;
    wB = (25.0f / 16.0f) * wB - (9.0f / 16.0f);
    const float w = wB * wA;

    aC += c * w;
    aW += w;
}

kernel void fsr1_easu_cs(
    uint2 gid [[thread_position_in_grid]],
    constant Fsr1EasuUniforms &u [[buffer(0)]],
    texture2d<float, access::sample> srcColor [[texture(0)]],
    sampler linearSampler [[sampler(0)]],
    texture2d<float, access::write> outEasuColor [[texture(1)]])
{
    const uint outW = uint(u.con3.z + 0.5f);
    const uint outH = uint(u.con3.w + 0.5f);
    if (gid.x >= outW || gid.y >= outH)
    {
        return;
    }

    const bool isHdr = (u.inputAndFlags.z > 0.5f);
    const float2 invIn = u.con1.xy;
    const float2 maxPx = max(u.inputAndFlags.xy - float2(1.0f), float2(0.0f));

    // Map output pixel center to input pixel space.
    const float2 pp = float2(gid) * u.con0.xy + u.con0.zw;
    const float2 fp = floor(pp);
    const float2 f = pp - fp;

    // 12-tap cross neighborhood:
    //       b c
    //     e f g h
    //     i j k l
    //       n o
    const float3 b = sample_perceptual_texel(srcColor, linearSampler, fp + float2( 0.0f, -1.0f), invIn, maxPx, isHdr).rgb;
    const float3 c = sample_perceptual_texel(srcColor, linearSampler, fp + float2( 1.0f, -1.0f), invIn, maxPx, isHdr).rgb;
    const float3 e = sample_perceptual_texel(srcColor, linearSampler, fp + float2(-1.0f,  0.0f), invIn, maxPx, isHdr).rgb;
    const float3 f0 = sample_perceptual_texel(srcColor, linearSampler, fp + float2( 0.0f,  0.0f), invIn, maxPx, isHdr).rgb;
    const float3 g = sample_perceptual_texel(srcColor, linearSampler, fp + float2( 1.0f,  0.0f), invIn, maxPx, isHdr).rgb;
    const float3 h = sample_perceptual_texel(srcColor, linearSampler, fp + float2( 2.0f,  0.0f), invIn, maxPx, isHdr).rgb;
    const float3 i = sample_perceptual_texel(srcColor, linearSampler, fp + float2(-1.0f,  1.0f), invIn, maxPx, isHdr).rgb;
    const float3 j = sample_perceptual_texel(srcColor, linearSampler, fp + float2( 0.0f,  1.0f), invIn, maxPx, isHdr).rgb;
    const float3 k = sample_perceptual_texel(srcColor, linearSampler, fp + float2( 1.0f,  1.0f), invIn, maxPx, isHdr).rgb;
    const float3 l = sample_perceptual_texel(srcColor, linearSampler, fp + float2( 2.0f,  1.0f), invIn, maxPx, isHdr).rgb;
    const float3 n = sample_perceptual_texel(srcColor, linearSampler, fp + float2( 0.0f,  2.0f), invIn, maxPx, isHdr).rgb;
    const float3 o = sample_perceptual_texel(srcColor, linearSampler, fp + float2( 1.0f,  2.0f), invIn, maxPx, isHdr).rgb;

    // FSR perceptual luma (0.5*B + R + 2*G normalized -> approx 0.25*R + 0.5*G + 0.125*B)
    const float bL = b.b * 0.5f + (b.r * 0.5f + b.g);
    const float cL = c.b * 0.5f + (c.r * 0.5f + c.g);
    const float eL = e.b * 0.5f + (e.r * 0.5f + e.g);
    const float fL = f0.b * 0.5f + (f0.r * 0.5f + f0.g);
    const float gL = g.b * 0.5f + (g.r * 0.5f + g.g);
    const float hL = h.b * 0.5f + (h.r * 0.5f + h.g);
    const float iL = i.b * 0.5f + (i.r * 0.5f + i.g);
    const float jL = j.b * 0.5f + (j.r * 0.5f + j.g);
    const float kL = k.b * 0.5f + (k.r * 0.5f + k.g);
    const float lL = l.b * 0.5f + (l.r * 0.5f + l.g);
    const float nL = n.b * 0.5f + (n.r * 0.5f + n.g);
    const float oL = o.b * 0.5f + (o.r * 0.5f + o.g);

    float2 dir = float2(0.0f);
    float len = 0.0f;
    fsr_easu_set(dir, len, f, true,  false, false, false, bL, eL, fL, gL, jL);
    fsr_easu_set(dir, len, f, false, true,  false, false, cL, fL, gL, hL, kL);
    fsr_easu_set(dir, len, f, false, false, true,  false, fL, iL, jL, kL, nL);
    fsr_easu_set(dir, len, f, false, false, false, true,  gL, jL, kL, lL, oL);

    float2 dir2 = dir * dir;
    float dirR = dir2.x + dir2.y;
    const bool zro = (dirR < (1.0f / 32768.0f));
    dirR = rsqrt(max(dirR, 1e-8f));
    dir = zro ? float2(1.0f, 0.0f) : (dir * dirR);

    len = len * 0.5f;
    len *= len;

    // Anisotropic stretch along detected edge direction.
    const float stretch = (dir.x * dir.x + dir.y * dir.y) / max(abs(dir.x), abs(dir.y));
    const float2 len2 = float2(1.0f + (stretch - 1.0f) * len, 1.0f - 0.5f * len);
    const float lob = 0.5f + ((1.0f / 4.0f - 0.04f) - 0.5f) * len;
    const float clp = 1.0f / max(lob, 1e-4f);

    // 4-corner deringing bounds (eliminates Lanczos2 overshoot/halos).
    const float3 min4 = min(min(f0, g), min(j, k));
    const float3 max4 = max(max(f0, g), max(j, k));

    float3 aC = float3(0.0f);
    float aW = 0.0f;
    fsr_easu_tap(aC, aW, float2( 0.0f, -1.0f) - f, dir, len2, lob, clp, b);
    fsr_easu_tap(aC, aW, float2( 1.0f, -1.0f) - f, dir, len2, lob, clp, c);
    fsr_easu_tap(aC, aW, float2(-1.0f,  0.0f) - f, dir, len2, lob, clp, e);
    fsr_easu_tap(aC, aW, float2( 0.0f,  0.0f) - f, dir, len2, lob, clp, f0);
    fsr_easu_tap(aC, aW, float2( 1.0f,  0.0f) - f, dir, len2, lob, clp, g);
    fsr_easu_tap(aC, aW, float2( 2.0f,  0.0f) - f, dir, len2, lob, clp, h);
    fsr_easu_tap(aC, aW, float2(-1.0f,  1.0f) - f, dir, len2, lob, clp, i);
    fsr_easu_tap(aC, aW, float2( 0.0f,  1.0f) - f, dir, len2, lob, clp, j);
    fsr_easu_tap(aC, aW, float2( 1.0f,  1.0f) - f, dir, len2, lob, clp, k);
    fsr_easu_tap(aC, aW, float2( 2.0f,  1.0f) - f, dir, len2, lob, clp, l);
    fsr_easu_tap(aC, aW, float2( 0.0f,  2.0f) - f, dir, len2, lob, clp, n);
    fsr_easu_tap(aC, aW, float2( 1.0f,  2.0f) - f, dir, len2, lob, clp, o);

    const float3 pOut = clamp(aC / max(aW, 1e-5f), min4, max4);
    outEasuColor.write(float4(from_perceptual(pOut, isHdr), 1.0f), gid);
}
