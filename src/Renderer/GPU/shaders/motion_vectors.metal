// SPDX-License-Identifier: AGPL-3.0-or-later
// Offline-compiled Metal 3.0 compute shader for Tier B Orthographic 2D Motion Vectors
// & Upright-Sprite Reactive Mask stamping (MOD-039 / ADR-006).
//
// SDL_GPU Metal Compute Resource Contract (SDL_gpu.h):
//   [[buffer(0)]]  : MotionVectorUniforms (uniform slot 0)
//   [[texture(0)]] : Depth D32_FLOAT (compute sampler slot 0)
//   [[sampler(0)]] : Nearest sampler (compute sampler slot 0)
//   [[texture(1)]] : MotionVectors RG16_FLOAT (read-write storage texture 0)
//   [[texture(2)]] : ReactiveMask R8_UNORM (read-write storage texture 1)

#include <metal_stdlib>
using namespace metal;

constant uint kMaxMobileMotionRects = 32u;

struct MotionVectorUniforms
{
    float4x4 prevViewProjInvCurrViewProj;
    float4 targetSizeAndInv; // xy = (width, height), zw = (1/width, 1/height)
    float4 flags;            // x = historyReset, y = mobileCount, z = clearReactive, w = reserved
    float4 mobileRects[kMaxMobileMotionRects];       // minU, minV, maxU, maxV
    float4 mobileVelAndFlags[kMaxMobileMotionRects]; // velU, velV, reactiveUnorm, active
};

static inline float sanitize_velocity(float v)
{
    return (isnan(v) || isinf(v)) ? 0.0f : clamp(v, -8.0f, 8.0f);
}

kernel void cs_diorama_motion_vectors(
    uint2 gid [[thread_position_in_grid]],
    constant MotionVectorUniforms &u [[buffer(0)]],
    depth2d<float, access::sample> uDepthTex [[texture(0)]],
    sampler sDepth [[sampler(0)]],
    texture2d<float, access::write> outMotion [[texture(1)]],
    texture2d<float, access::write> outReactive [[texture(2)]])
{
    const uint width = uint(u.targetSizeAndInv.x + 0.5f);
    const uint height = uint(u.targetSizeAndInv.y + 0.5f);
    if (gid.x >= width || gid.y >= height)
    {
        return;
    }

    const float2 uv = (float2(gid) + float2(0.5f)) * u.targetSizeAndInv.zw;
    const float depth = clamp(uDepthTex.sample(sDepth, uv), 0.0f, 1.0f);

    float2 motionUV = float2(0.0f);
    const bool historyReset = (u.flags.x > 0.5f);

    if (!historyReset)
    {
        // Reconstruct current clip-space point in Metal NDC (top-left UV -> Y-up NDC, ZO depth).
        const float4 currClip = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f);
        const float4 prevClip = u.prevViewProjInvCurrViewProj * currClip;
        const float invW = (abs(prevClip.w) > 1e-6f) ? (1.0f / prevClip.w) : 1.0f;
        const float2 prevNdc = prevClip.xy * invW;
        const float2 prevUV = float2(prevNdc.x * 0.5f + 0.5f, 0.5f - prevNdc.y * 0.5f);
        motionUV = uv - prevUV;
    }

    float reactive = 0.0f;
    const uint mobileCount = min(uint(u.flags.y + 0.5f), kMaxMobileMotionRects);
    for (uint i = 0u; i < mobileCount; ++i)
    {
        const float4 rect = u.mobileRects[i];
        const float4 vf = u.mobileVelAndFlags[i];
        if (vf.w > 0.5f && uv.x >= rect.x && uv.x <= rect.z && uv.y >= rect.y && uv.y <= rect.w)
        {
            if (!historyReset)
            {
                motionUV += vf.xy;
            }
            reactive = max(reactive, clamp(vf.z, 0.0f, 1.0f));
        }
    }

    const float2 safeMotion = float2(sanitize_velocity(motionUV.x), sanitize_velocity(motionUV.y));
    outMotion.write(float4(safeMotion.x, safeMotion.y, 0.0f, 0.0f), gid);

    if (u.flags.z > 0.5f || reactive > 0.0f)
    {
        outReactive.write(float4(reactive, 0.0f, 0.0f, 0.0f), gid);
    }
}
