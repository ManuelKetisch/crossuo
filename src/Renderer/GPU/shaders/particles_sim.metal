// SPDX-License-Identifier: AGPL-3.0-or-later
// Offline-compiled Metal 3.0 compute shaders for MOD-042 100k GPU Particle & Spell VFX Engine.
//
// SDL_GPU Metal Compute Resource Contracts (verified against SDL_gpu_metal.m):
//   particles_spawn_cs:
//     [[buffer(0)]]  : ParticleSimUniforms (uniform slot 0)
//     [[buffer(1)]]  : const device GpuParticleRecord* spawnDescs (readonly storage buffer 0)
//     [[buffer(2)]]  : device GpuParticleRecord* particles (readwrite storage buffer 0)
//
//   particles_reset_indirect_cs:
//     [[buffer(0)]]  : device uint* indirectArgs (readwrite storage buffer 0)
//
//   particles_sim_cs:
//     [[buffer(0)]]  : ParticleSimUniforms (uniform slot 0)
//     [[buffer(1)]]  : device GpuParticleRecord* particles (readwrite storage buffer 0)
//     [[buffer(2)]]  : device uint* aliveIndices (readwrite storage buffer 1)
//     [[buffer(3)]]  : device atomic_uint* indirectArgs (readwrite storage buffer 2)
//     [[texture(0)]] : depth2d<float, access::sample> uDepthTex (compute sampler slot 0)
//     [[sampler(0)]] : sampler sDepth (compute sampler slot 0)

#include <metal_stdlib>
using namespace metal;

constant uint kParticleFlag_DepthBounce   = 1u << 2;
constant uint kParticleFlag_Turbulence    = 1u << 3;
constant uint kParticleFlag_OrbitalMoth   = 1u << 4;
constant uint kParticleFlag_ThermalCool   = 1u << 5;
constant uint kParticleFlag_SoftSmoke     = 1u << 6;
constant uint kParticleFlag_ArcaneDiamond = 1u << 7;
constant float kDepthBounceSurfaceThickness = 32.0f;
constant float kDepthBounceClearance = 0.05f;

struct GpuParticleRecord
{
    float4 posAndAge;      // xyz = world pos (logical UO px, z in [-1024, 1024]), w = age
    float4 velAndMaxLife;  // xyz = velocity (px/sec), w = maxLife (<= 0 means dead)
    float4 physicsParams;  // standard: (gravityZ, drag, restitution, friction);
                           // orbital moth: (orbitRx, orbitRy, signedOmega, startPhase)
    uint4 visualPacked;    // [0]=colorStart, [1]=colorEnd, [2]=sizeStart|End, [3]=emissive|flags
};

struct ParticleSimUniforms
{
    float4x4 viewProj;
    float4 timeAndDepth; // x = dt, y = simTime, z = nearZ, w = farZ
    uint4 counts;        // x = maxParticles, y = spawnCount, z = spawnStartSlot, w = clearPoolFlag
    float4 flags;        // x = hasDepthTex (1 or 0), yzw = reserved
};

static inline float depth_zo_to_world_z(float depthZO, float nearZ, float farZ)
{
    const float d = clamp(depthZO, 0.0f, 1.0f);
    return -nearZ - d * (farZ - nearZ);
}

// Divergence-free 2D curl-noise field derived from an analytic two-octave stream function psi(x, y, t).
// Produces smooth, organic swirling thermal updrafts for fire embers, smoke wisps, and arcane motes.
static inline float2 curl_noise_2d(float2 p, float t)
{
    const float2 q1 = p * 0.032f + float2(t * 0.68f, -t * 0.94f);
    const float2 q2 = p * 0.073f + float2(-t * 1.18f, t * 0.74f);
    const float dpsi_dx =
        cos(q1.x) * cos(q1.y) * 0.032f +
        0.48f * cos(q2.x + 1.37f) * cos(q2.y - 0.83f) * 0.073f;
    const float dpsi_dy =
        -sin(q1.x) * sin(q1.y) * 0.032f -
        0.48f * sin(q2.x + 1.37f) * sin(q2.y - 0.83f) * 0.073f;
    return float2(dpsi_dy, -dpsi_dx) * 420.0f;
}

kernel void particles_spawn_cs(
    uint gid [[thread_position_in_grid]],
    constant ParticleSimUniforms &u [[buffer(0)]],
    const device GpuParticleRecord *spawnDescs [[buffer(1)]],
    device GpuParticleRecord *particles [[buffer(2)]])
{
    const uint spawnCount = u.counts.y;
    const uint maxParticles = u.counts.x;
    if (gid >= spawnCount || maxParticles == 0u)
    {
        return;
    }

    const uint slot = (u.counts.z + gid) % maxParticles;
    particles[slot] = spawnDescs[gid];
}

kernel void particles_reset_indirect_cs(
    uint gid [[thread_position_in_grid]],
    device uint *indirectArgs [[buffer(0)]])
{
    if (gid != 0u)
    {
        return;
    }
    // Matches SDL_GPUIndirectDrawCommand layout (16 bytes):
    //   [0] num_vertices   = 6 (2 triangles per billboard/streak quad)
    //   [1] num_instances  = 0 (atomically incremented by particles_sim_cs)
    //   [2] first_vertex   = 0
    //   [3] first_instance = 0
    indirectArgs[0] = 6u;
    indirectArgs[1] = 0u;
    indirectArgs[2] = 0u;
    indirectArgs[3] = 0u;
}

kernel void particles_sim_cs(
    uint gid [[thread_position_in_grid]],
    constant ParticleSimUniforms &u [[buffer(0)]],
    device GpuParticleRecord *particles [[buffer(1)]],
    device uint *aliveIndices [[buffer(2)]],
    device atomic_uint *indirectArgs [[buffer(3)]],
    depth2d<float, access::sample> uDepthTex [[texture(0)]],
    sampler sDepth [[sampler(0)]])
{
    const uint maxParticles = u.counts.x;
    if (gid >= maxParticles)
    {
        return;
    }

    if (u.counts.w != 0u)
    {
        // Deterministic one-shot pool clear on first frame after allocation:
        // kill every slot outside frame-1's newly spawned ring slice [startSlot, startSlot + spawnCount).
        const uint startSlot = u.counts.z % maxParticles;
        const uint rel = (gid + maxParticles - startSlot) % maxParticles;
        if (u.counts.y < maxParticles && rel >= u.counts.y)
        {
            particles[gid].velAndMaxLife.w = 0.0f;
            particles[gid].posAndAge.w = 0.0f;
            return;
        }
    }

    GpuParticleRecord p = particles[gid];
    const float maxLife = p.velAndMaxLife.w;
    if (!(maxLife > 0.0f))
    {
        return;
    }

    const float dt = clamp(u.timeAndDepth.x, 0.0f, 0.1f);
    const float prevAge = p.posAndAge.w;
    const float nextAge = prevAge + dt;
    p.posAndAge.w = nextAge;
    if (!(nextAge < maxLife) || !(nextAge >= 0.0f))
    {
        p.velAndMaxLife.w = 0.0f;
        particles[gid] = p;
        return;
    }

    const uint pFlags = (p.visualPacked.w >> 16u) & 0xFFFFu;
    float3 vel = p.velAndMaxLife.xyz;
    float3 nextPos = p.posAndAge.xyz;

    if ((pFlags & kParticleFlag_OrbitalMoth) != 0u)
    {
        // Closed-orbit Lissajous / elliptical midpoint integration anchored to the lantern crown.
        // Because velocity is the exact analytic derivative of a bounded harmonic path, the moth
        // remains tightly orbiting the glass panes over its entire lifetime with zero drift.
        const float rx = p.physicsParams.x;
        const float ry = p.physicsParams.y;
        const float omega = p.physicsParams.z;
        const float phi = p.physicsParams.w;
        const float tMid = prevAge + 0.5f * dt;
        const bool isFigure8 = ((gid & 1u) != 0u);
        const float omegaY = isFigure8 ? (omega * 2.0f) : omega;
        const float phiY = isFigure8 ? (phi * 2.0f) : (phi + 0.52f);

        vel.x = -rx * omega * sin(omega * tMid + phi) +
                cos(tMid * 7.8f + phi * 3.1f) * 2.4f;
        vel.y = ry * omegaY * cos(omegaY * tMid + phiY) +
                sin(tMid * 9.4f + phi * 2.3f) * 1.6f;
        // Subtle front/back orbital depth oscillation stays cleanly around the lantern glass.
        vel.z = -0.28f * omega * sin(omega * tMid + phi);
        nextPos = p.posAndAge.xyz + vel * dt;
    }
    else
    {
        const float gravityZ = p.physicsParams.x;
        const float drag = clamp(p.physicsParams.y, 0.0f, 32.0f);
        const float restitution = clamp(p.physicsParams.z, 0.0f, 1.0f);
        const float friction = clamp(p.physicsParams.w, 0.0f, 1.0f);

        vel.z += gravityZ * dt;

        // Thermal buoyancy along screen-up (-Y) for incandescent fire embers & rising heat wisps.
        if ((pFlags & kParticleFlag_ThermalCool) != 0u)
        {
            const float lifeFrac = clamp(nextAge / max(maxLife, 1e-4f), 0.0f, 1.0f);
            vel.y -= mix(26.0f, 6.0f, lifeFrac) * dt;
        }
        else if ((pFlags & kParticleFlag_SoftSmoke) != 0u)
        {
            vel.y -= 12.0f * dt;
        }
        else if ((pFlags & kParticleFlag_ArcaneDiamond) != 0u)
        {
            // Gentle helical upward drift inside moongate/arcane fields.
            const float phase = u.timeAndDepth.y * 3.0f + float(gid & 255u) * 0.41f;
            vel.x += cos(phase) * 26.0f * dt;
            vel.y -= 16.0f * dt;
        }

        if ((pFlags & kParticleFlag_Turbulence) != 0u)
        {
            const float2 curl = curl_noise_2d(
                p.posAndAge.xy + float2(float(gid & 31u) * 3.7f, float((gid >> 5u) & 31u) * 2.9f),
                u.timeAndDepth.y);
            const float turbScale = ((pFlags & kParticleFlag_SoftSmoke) != 0u) ? 0.55f : 1.0f;
            vel.x += curl.x * turbScale * dt;
            vel.y += curl.y * (0.45f * turbScale) * dt;
        }

        const float dragFactor = clamp(1.0f - drag * dt, 0.0f, 1.0f);
        vel *= dragFactor;

        const float prevZ = p.posAndAge.z;
        nextPos = p.posAndAge.xyz + vel * dt;

        // Sample orthographic DioramaGBuffer D32_FLOAT depth to bounce off 3D floors/cliffs/walls.
        if ((pFlags & kParticleFlag_DepthBounce) != 0u && u.flags.x > 0.5f)
        {
            const float4 clip = u.viewProj * float4(nextPos, 1.0f);
            const float invW = (abs(clip.w) > 1e-6f) ? (1.0f / clip.w) : 1.0f;
            const float2 ndc = clip.xy * invW;
            const float2 uv = float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f);

            if (uv.x >= 0.0f && uv.x <= 1.0f && uv.y >= 0.0f && uv.y <= 1.0f)
            {
                const float surfaceDepthZO = clamp(uDepthTex.sample(sDepth, uv), 0.0f, 1.0f);
                if (surfaceDepthZO > 0.0001f && surfaceDepthZO < 0.9999f)
                {
                    const float surfaceZ =
                        depth_zo_to_world_z(surfaceDepthZO, u.timeAndDepth.z, u.timeAndDepth.w);
                    if (vel.z < 0.0f && nextPos.z <= surfaceZ &&
                        prevZ >= (surfaceZ - kDepthBounceSurfaceThickness))
                    {
                        nextPos.z = surfaceZ + kDepthBounceClearance;
                        vel.z = -vel.z * restitution;
                        const float tangentialDamp = 1.0f - friction;
                        vel.x *= tangentialDamp;
                        vel.y *= tangentialDamp;
                    }
                }
            }
        }
    }

    p.posAndAge.xyz = nextPos;
    p.velAndMaxLife.xyz = vel;
    particles[gid] = p;

    // Atomically compact alive particle index & increment SDL_GPUIndirectDrawCommand.num_instances.
    const uint outSlot = atomic_fetch_add_explicit(&indirectArgs[1], 1u, memory_order_relaxed);
    if (outSlot < maxParticles)
    {
        aliveIndices[outSlot] = gid;
    }
}
