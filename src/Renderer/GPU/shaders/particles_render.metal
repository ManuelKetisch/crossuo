// SPDX-License-Identifier: AGPL-3.0-or-later
// Offline-compiled Metal 3.0 vertex & fragment shaders for MOD-042 Indirect GPU Particles.
//
// SDL_GPU Metal Graphics Resource Contracts (verified against SDL_gpu_metal.m):
//   Vertex stage (particles_vs):
//     [[buffer(0)]]  : ParticleRenderUniforms (vertex uniform slot 0)
//     [[buffer(1)]]  : const device GpuParticleRecord* particles (vertex storage buffer 0)
//     [[buffer(2)]]  : const device uint* aliveIndices (vertex storage buffer 1)
//
//   Fragment stage (particles_fs):
//     [[buffer(0)]]  : ParticleRenderUniforms (fragment uniform slot 0)
//     [[texture(0)]] : depth2d<float, access::sample> uDepthTex (fragment sampler slot 0)
//     [[sampler(0)]] : sampler sDepth (fragment sampler slot 0)

#include <metal_stdlib>
using namespace metal;

constant uint kParticleFlag_VelocityStreak = 1u << 0;
constant uint kParticleFlag_AdditiveBlend  = 1u << 1;
constant uint kParticleFlag_OrbitalMoth    = 1u << 4;
constant uint kParticleFlag_ThermalCool    = 1u << 5;
constant uint kParticleFlag_SoftSmoke      = 1u << 6;
constant uint kParticleFlag_ArcaneDiamond  = 1u << 7;
constant float kMaxPackedSizePx = 256.0f;
constant float kMaxPackedEmissive = 32.0f;

struct GpuParticleRecord
{
    float4 posAndAge;      // xyz = world pos (logical UO px, z in [-1024, 1024]), w = age
    float4 velAndMaxLife;  // xyz = velocity (px/sec), w = maxLife
    float4 physicsParams;  // standard: (gravityZ, drag, restitution, friction);
                           // orbital moth: (orbitRx, orbitRy, signedOmega, startPhase)
    uint4 visualPacked;    // [0]=colorStart, [1]=colorEnd, [2]=sizeStart|End, [3]=emissive|flags
};

struct ParticleRenderUniforms
{
    float4x4 viewProj;
    float4 targetSizeAndInv; // xy = (width, height), zw = (1/width, 1/height)
    float4 depthParams;      // x = nearZ, y = farZ, z = softFadeWorldUnits, w = enableSoftDepthFade
    float4 flags;            // x = hasHardwareDepth (1 or 0), y = simTime, z = logicalToTargetScale, w = reserved
};

struct ParticleVSOut
{
    float4 position [[position]];
    float2 localUv;       // [-1, 1] across quad
    float4 hdrColor;      // linear HDR rgb + alpha
    float2 screenUv;      // [0, 1] top-left Metal UV
    float particleDepth;  // orthographic ZO depth [0, 1]
    float lifeFrac;       // normalized age [0, 1]
    float seedPhase;      // deterministic per-particle phase [0, 6.283]
    uint pFlags [[flat]]; // packed particle behavior flags
};

static inline float4 unpack_unorm4x8(uint packed)
{
    return float4(
        float(packed & 0xFFu),
        float((packed >> 8u) & 0xFFu),
        float((packed >> 16u) & 0xFFu),
        float((packed >> 24u) & 0xFFu)) * (1.0f / 255.0f);
}

static inline float depth_zo_to_world_z(float depthZO, float nearZ, float farZ)
{
    return -nearZ - clamp(depthZO, 0.0f, 1.0f) * (farZ - nearZ);
}

constant float2 kQuadCorners[6] = {
    float2(-1.0f, -1.0f),
    float2( 1.0f, -1.0f),
    float2( 1.0f,  1.0f),
    float2(-1.0f, -1.0f),
    float2( 1.0f,  1.0f),
    float2(-1.0f,  1.0f),
};

vertex ParticleVSOut particles_vs(
    uint vertexId [[vertex_id]],
    uint instanceId [[instance_id]],
    constant ParticleRenderUniforms &u [[buffer(0)]],
    const device GpuParticleRecord *particles [[buffer(1)]],
    const device uint *aliveIndices [[buffer(2)]])
{
    const uint particleIdx = aliveIndices[instanceId];
    const GpuParticleRecord p = particles[particleIdx];

    const float life = max(p.velAndMaxLife.w, 1e-4f);
    const float t = clamp(p.posAndAge.w / life, 0.0f, 1.0f);

    const float4 cStart = unpack_unorm4x8(p.visualPacked.x);
    const float4 cEnd = unpack_unorm4x8(p.visualPacked.y);
    const float4 baseColor = mix(cStart, cEnd, t);

    const float pxScale = clamp((u.flags.z > 0.05f) ? u.flags.z : 1.0f, 0.5f, 4.0f);
    const float sizeStart = float(p.visualPacked.z & 0xFFFFu) * (kMaxPackedSizePx / 65535.0f);
    const float sizeEnd = float((p.visualPacked.z >> 16u) & 0xFFFFu) * (kMaxPackedSizePx / 65535.0f);
    const float halfSizePx = max(0.75f, 0.5f * mix(sizeStart, sizeEnd, t) * pxScale);

    const float emissiveBoost =
        float(p.visualPacked.w & 0xFFFFu) * (kMaxPackedEmissive / 65535.0f);
    const uint pFlags = (p.visualPacked.w >> 16u) & 0xFFFFu;
    const bool isStreak = (pFlags & kParticleFlag_VelocityStreak) != 0u;
    const bool isMoth = (pFlags & kParticleFlag_OrbitalMoth) != 0u;
    const bool isSmoke = (pFlags & kParticleFlag_SoftSmoke) != 0u;
    const bool isArcane = (pFlags & kParticleFlag_ArcaneDiamond) != 0u;

    const float seedPhase = fract(float(particleIdx) * 0.6180339887f) * 6.2831853f;
    const float4 centerClip = u.viewProj * float4(p.posAndAge.xyz, 1.0f);
    const float2 corner = kQuadCorners[vertexId % 6u];

    float2 offsetPx = corner * halfSizePx;
    if (isStreak)
    {
        const float4 nextClip = u.viewProj * float4(p.posAndAge.xyz + p.velAndMaxLife.xyz * 0.035f, 1.0f);
        const float2 deltaNdc = nextClip.xy - centerClip.xy;
        const float2 deltaPx = float2(
            deltaNdc.x * 0.5f * u.targetSizeAndInv.x,
            -deltaNdc.y * 0.5f * u.targetSizeAndInv.y);
        const float lenPx = length(deltaPx);
        if (lenPx > 0.35f)
        {
            const float2 fwd = deltaPx / lenPx;
            const float2 right = float2(-fwd.y, fwd.x);
            const float stretchHalf = clamp(lenPx * 0.90f, halfSizePx * 1.25f, halfSizePx * 5.2f);
            const float widthHalf = halfSizePx * 0.58f;
            offsetPx = right * (corner.x * widthHalf) + fwd * (corner.y * stretchHalf);
        }
    }
    else if (isMoth)
    {
        // Orient moth body along its curved flight tangent with wings spanning perpendicularly.
        const float4 nextClip = u.viewProj * float4(p.posAndAge.xyz + p.velAndMaxLife.xyz * 0.04f, 1.0f);
        const float2 deltaNdc = nextClip.xy - centerClip.xy;
        const float2 deltaPx = float2(
            deltaNdc.x * 0.5f * u.targetSizeAndInv.x,
            -deltaNdc.y * 0.5f * u.targetSizeAndInv.y);
        const float lenPx = length(deltaPx);
        const float2 fwd = (lenPx > 0.15f) ? (deltaPx / lenPx) : float2(0.0f, -1.0f);
        const float2 right = float2(-fwd.y, fwd.x);
        offsetPx = right * (corner.x * halfSizePx * 1.30f) + fwd * (corner.y * halfSizePx * 0.95f);
    }
    else if (isSmoke || isArcane)
    {
        const float rot = seedPhase + t * (isSmoke ? 1.15f : 0.75f);
        const float cs = cos(rot);
        const float sn = sin(rot);
        const float2 rotCorner = float2(
            corner.x * cs - corner.y * sn,
            corner.x * sn + corner.y * cs);
        offsetPx = rotCorner * halfSizePx;
    }

    // Convert pixel offset to Metal NDC offset (+Y up in NDC, +Y down in screen pixels).
    const float2 ndcOffset = float2(
        offsetPx.x * 2.0f * u.targetSizeAndInv.z,
        -offsetPx.y * 2.0f * u.targetSizeAndInv.w);

    float4 clipPos = centerClip;
    clipPos.xy += ndcOffset * clipPos.w;

    const float invW = (abs(clipPos.w) > 1e-6f) ? (1.0f / clipPos.w) : 1.0f;
    const float2 ndcPos = clipPos.xy * invW;
    const float depthZO = clamp(clipPos.z * invW, 0.0f, 1.0f);

    ParticleVSOut out;
    out.position = clipPos;
    out.localUv = corner;
    out.hdrColor = float4(baseColor.rgb * max(emissiveBoost, 0.0f), baseColor.a);
    out.screenUv = float2(ndcPos.x * 0.5f + 0.5f, 0.5f - ndcPos.y * 0.5f);
    out.particleDepth = depthZO;
    out.lifeFrac = t;
    out.seedPhase = seedPhase;
    out.pFlags = pFlags;
    return out;
}

fragment float4 particles_fs(
    ParticleVSOut in [[stage_in]],
    constant ParticleRenderUniforms &u [[buffer(0)]],
    depth2d<float, access::sample> uDepthTex [[texture(0)]],
    sampler sDepth [[sampler(0)]])
{
    const float2 p = in.localUv;
    const float t = clamp(in.lifeFrac, 0.0f, 1.0f);
    const float simTime = u.flags.y;
    const bool isAdditive = (in.pFlags & kParticleFlag_AdditiveBlend) != 0u;
    const bool isStreak = (in.pFlags & kParticleFlag_VelocityStreak) != 0u;
    const bool isMoth = (in.pFlags & kParticleFlag_OrbitalMoth) != 0u;
    const bool isThermal = (in.pFlags & kParticleFlag_ThermalCool) != 0u;
    const bool isSmoke = (in.pFlags & kParticleFlag_SoftSmoke) != 0u;
    const bool isArcane = (in.pFlags & kParticleFlag_ArcaneDiamond) != 0u;

    float3 outRgb = in.hdrColor.rgb;
    float alpha = 0.0f;

    if (isMoth)
    {
        // Crisp nocturnal lantern moth silhouette: tiny elongated warm-ivory body + rapid
        // fluttering translucent wing lobes catching lantern rim-light (zero blurry blobs).
        const float radialSq = dot(p, p);
        if (radialSq >= 1.15f)
        {
            discard_fragment();
        }
        const float lifeEnv = smoothstep(0.0f, 0.16f, t) * smoothstep(1.0f, 0.78f, t);
        const float flutterWave = sin(simTime * 31.0f + in.seedPhase * 13.0f);
        const float wingSpread = 0.68f + 0.32f * flutterWave;

        const float bodyD = length(float2(p.x * 4.4f, p.y * 1.95f));
        const float body = smoothstep(1.0f, 0.15f, bodyD);

        const float2 wingP = float2(
            (abs(p.x) - 0.34f * wingSpread) / max(0.46f * wingSpread, 0.18f),
            (p.y + 0.06f) * 1.55f);
        const float wings =
            smoothstep(1.0f, 0.18f, length(wingP)) * (0.56f + 0.44f * (0.5f + 0.5f * flutterWave));

        const float tightGlint = exp(-radialSq * 8.5f) * 0.28f;
        const float shape = clamp(max(body, wings * 0.90f) + tightGlint, 0.0f, 1.0f);
        const float3 bodyHighlight = float3(1.18f, 1.04f, 0.80f) * 1.55f;
        outRgb = mix(in.hdrColor.rgb, bodyHighlight, body * 0.60f);
        alpha = in.hdrColor.a * shape * lifeEnv;
    }
    else if (isThermal)
    {
        // Velocity-aligned incandescent ember streak with hot white-gold head -> molten amber ->
        // cooling crimson tail along physical blackbody cooling gradient.
        const float tailProgress = clamp((p.y + 1.0f) * 0.5f, 0.0f, 1.0f);
        const float widthTaper = mix(0.28f, 1.0f, tailProgress);
        const float dx = p.x / widthTaper;
        const float dy = (p.y - 0.18f) * ((p.y > 0.18f) ? 1.30f : 0.85f);
        const float r2 = dx * dx + dy * dy;
        if (r2 >= 1.0f)
        {
            discard_fragment();
        }
        const float hotCore = exp(-r2 * 14.0f);
        const float emberTrail = exp(-r2 * 4.0f) * smoothstep(1.0f, 0.08f, sqrt(r2));
        const float coolT = clamp(t * 0.92f + (1.0f - tailProgress) * 0.24f, 0.0f, 1.0f);
        const float3 cWhiteGold = float3(1.00f, 0.96f, 0.82f);
        const float3 cAmber = float3(1.00f, 0.50f, 0.10f);
        const float3 cCrimson = float3(0.76f, 0.10f, 0.02f);
        const float3 blackbody = (coolT < 0.36f)
            ? mix(cWhiteGold, cAmber, coolT / 0.36f)
            : mix(cAmber, cCrimson, (coolT - 0.36f) / 0.64f);

        const float crackle = 0.84f + 0.16f * sin(simTime * 25.0f + in.seedPhase * 23.0f);
        const float lifeEnv = smoothstep(0.0f, 0.07f, t) * pow(max(1.0f - t, 0.0f), 1.30f);
        const float hdrGain = max(max(in.hdrColor.r, max(in.hdrColor.g, in.hdrColor.b)), 1.0f);
        outRgb = mix(blackbody * hdrGain, cWhiteGold * (hdrGain * 1.45f), hotCore * (1.0f - 0.55f * t)) *
                 crackle;
        alpha = in.hdrColor.a * clamp(emberTrail * 0.68f + hotCore * 0.96f, 0.0f, 1.0f) * lifeEnv;
    }
    else if (isSmoke)
    {
        // Silky, low-opacity organic curling heat wisp / warm smoke puff (premultiplied alpha).
        const float r = length(p);
        if (r >= 1.0f)
        {
            discard_fragment();
        }
        const float lobe1 = sin(p.x * 3.1f + p.y * 2.3f + in.seedPhase) *
                            cos(p.y * 2.6f - p.x * 1.9f + t * 2.1f);
        const float lobe2 = sin(p.x * 5.0f - p.y * 4.2f - in.seedPhase * 1.7f);
        const float wispMask = clamp(0.62f + 0.25f * lobe1 + 0.13f * lobe2, 0.15f, 1.0f);
        const float radial = pow(max(0.0f, 1.0f - r * r), 2.15f);
        const float lifeEnv = smoothstep(0.0f, 0.24f, t) * smoothstep(1.0f, 0.50f, t);
        alpha = in.hdrColor.a * radial * wispMask * lifeEnv;
    }
    else if (isArcane)
    {
        // Crisp 4-point diamond/star spectral arcane mote for moongates and spell fields.
        const float radialSq = dot(p, p);
        if (radialSq >= 1.0f)
        {
            discard_fragment();
        }
        const float starDist = pow(abs(p.x), 0.72f) + pow(abs(p.y), 0.72f);
        const float star = exp(-starDist * 3.8f);
        const float diamondCore = exp(-radialSq * 14.0f);
        const float halo = exp(-radialSq * 4.5f) * smoothstep(1.0f, 0.15f, sqrt(radialSq)) * 0.35f;
        const float twinkle = 0.76f + 0.24f * sin(simTime * 15.0f + in.seedPhase * 19.0f);
        const float lifeEnv = smoothstep(0.0f, 0.14f, t) * (1.0f - t * t);
        outRgb = mix(in.hdrColor.rgb, in.hdrColor.rgb * 1.45f + float3(0.35f), diamondCore * 0.65f) *
                 twinkle;
        alpha = in.hdrColor.a * clamp(star * 0.78f + diamondCore * 0.85f + halo, 0.0f, 1.0f) * lifeEnv;
    }
    else
    {
        // Crisp specular core + tight exponential bloom falloff (no flat blurry discs).
        const float radialSq = dot(p, p);
        if (radialSq >= 1.0f)
        {
            discard_fragment();
        }
        const float core = exp(-radialSq * (isStreak ? 10.0f : 9.0f));
        const float soft = exp(-radialSq * (isStreak ? 3.2f : 4.2f)) * smoothstep(1.0f, 0.12f, sqrt(radialSq));
        const float lifeEnv = smoothstep(0.0f, 0.12f, t) * smoothstep(1.0f, 0.78f, t);
        const float shape = clamp(soft * 0.62f + core * 0.75f, 0.0f, 1.0f);
        outRgb = mix(in.hdrColor.rgb, in.hdrColor.rgb * 1.30f + float3(0.18f), core * (isAdditive ? 0.55f : 0.0f));
        alpha = in.hdrColor.a * shape * (isStreak ? 1.0f : lifeEnv);
    }

    // Optional soft-particle depth fade against DioramaGBuffer D32_FLOAT.
    if (u.depthParams.w > 0.5f)
    {
        const float sceneDepth = clamp(uDepthTex.sample(sDepth, in.screenUv), 0.0f, 1.0f);
        if (u.flags.x < 0.5f && in.particleDepth > sceneDepth)
        {
            discard_fragment();
        }
        const float sceneZ = depth_zo_to_world_z(sceneDepth, u.depthParams.x, u.depthParams.y);
        const float particleZ =
            depth_zo_to_world_z(in.particleDepth, u.depthParams.x, u.depthParams.y);
        const float distAboveSurface = particleZ - sceneZ;
        const float softFade = clamp(distAboveSurface / max(u.depthParams.z, 1e-3f), 0.0f, 1.0f);
        alpha *= softFade;
    }

    if (alpha <= 0.001f)
    {
        discard_fragment();
    }

    // Premultiplied HDR output:
    //   additive -> alpha channel = 0.0 -> pure additive HDR glow under ONE / 1-SRC_ALPHA.
    //   alpha    -> alpha channel = alpha -> standard premultiplied alpha blending.
    const float outAlpha = alpha * (isAdditive ? 0.0f : 1.0f);
    return float4(outRgb * alpha, outAlpha);
}
