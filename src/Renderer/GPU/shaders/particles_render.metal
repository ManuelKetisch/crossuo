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
constant uint kParticleFlag_AdditiveBlend = 1u << 1;
constant float kMaxPackedSizePx = 256.0f;
constant float kMaxPackedEmissive = 32.0f;

struct GpuParticleRecord
{
    float4 posAndAge;      // xyz = world pos (logical UO px, z in [-1024, 1024]), w = age
    float4 velAndMaxLife;  // xyz = velocity (px/sec), w = maxLife
    float4 physicsParams;  // x = gravityZ, y = drag, z = restitution, w = friction
    uint4 visualPacked;    // [0]=colorStart, [1]=colorEnd, [2]=sizeStart|End, [3]=emissive|flags
};

struct ParticleRenderUniforms
{
    float4x4 viewProj;
    float4 targetSizeAndInv; // xy = (width, height), zw = (1/width, 1/height)
    float4 depthParams;      // x = nearZ, y = farZ, z = softFadeWorldUnits, w = enableSoftDepthFade
    float4 flags;            // x = hasHardwareDepth (1 or 0), yzw = reserved
};

struct ParticleVSOut
{
    float4 position [[position]];
    float2 localUv;       // [-1, 1] across quad
    float4 hdrColor;      // linear HDR rgb + alpha
    float2 screenUv;      // [0, 1] top-left Metal UV
    float particleDepth;  // orthographic ZO depth [0, 1]
    float additiveFactor; // 1.0 = pure additive (out.a = 0), 0.0 = premultiplied alpha
    float streakFactor;   // 1.0 = elongated streak kernel, 0.0 = radial glow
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

    const float sizeStart = float(p.visualPacked.z & 0xFFFFu) * (kMaxPackedSizePx / 65535.0f);
    const float sizeEnd = float((p.visualPacked.z >> 16u) & 0xFFFFu) * (kMaxPackedSizePx / 65535.0f);
    const float halfSizePx = max(0.5f, 0.5f * mix(sizeStart, sizeEnd, t));

    const float emissiveBoost =
        float(p.visualPacked.w & 0xFFFFu) * (kMaxPackedEmissive / 65535.0f);
    const uint pFlags = (p.visualPacked.w >> 16u) & 0xFFFFu;
    const bool isStreak = (pFlags & kParticleFlag_VelocityStreak) != 0u;
    const bool isAdditive = (pFlags & kParticleFlag_AdditiveBlend) != 0u;

    const float4 centerClip = u.viewProj * float4(p.posAndAge.xyz, 1.0f);
    const float2 corner = kQuadCorners[vertexId % 6u];

    float2 offsetPx = corner * halfSizePx;
    if (isStreak)
    {
        const float4 nextClip = u.viewProj * float4(p.posAndAge.xyz + p.velAndMaxLife.xyz * 0.03f, 1.0f);
        const float2 deltaNdc = nextClip.xy - centerClip.xy;
        const float2 deltaPx = float2(
            deltaNdc.x * 0.5f * u.targetSizeAndInv.x,
            -deltaNdc.y * 0.5f * u.targetSizeAndInv.y);
        const float lenPx = length(deltaPx);
        if (lenPx > 0.5f)
        {
            const float2 fwd = deltaPx / lenPx;
            const float2 right = float2(-fwd.y, fwd.x);
            const float stretchHalf = clamp(lenPx * 0.65f, halfSizePx, halfSizePx * 5.0f);
            offsetPx = right * (corner.x * halfSizePx * 0.55f) + fwd * (corner.y * stretchHalf);
        }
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
    out.additiveFactor = isAdditive ? 1.0f : 0.0f;
    out.streakFactor = isStreak ? 1.0f : 0.0f;
    return out;
}

fragment float4 particles_fs(
    ParticleVSOut in [[stage_in]],
    constant ParticleRenderUniforms &u [[buffer(0)]],
    depth2d<float, access::sample> uDepthTex [[texture(0)]],
    sampler sDepth [[sampler(0)]])
{
    const float2 p = in.localUv;
    const float radialSq = dot(p, p);
    if (radialSq >= 1.0f)
    {
        discard_fragment();
    }

    // Soft radial disc for billboards; tighter core + elongated falloff for velocity streaks.
    const float radialShape = pow(max(0.0f, 1.0f - radialSq), mix(1.8f, 1.25f, in.streakFactor));
    float alpha = in.hdrColor.a * radialShape;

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
    //   additiveFactor == 1 -> alpha channel = 0.0 -> pure additive HDR glow under ONE / 1-SRC_ALPHA.
    //   additiveFactor == 0 -> alpha channel = alpha -> standard premultiplied alpha blending.
    const float outAlpha = alpha * (1.0f - in.additiveFactor);
    return float4(in.hdrColor.rgb * alpha, outAlpha);
}
