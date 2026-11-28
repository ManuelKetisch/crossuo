// SPDX-License-Identifier: AGPL-3.0-or-later

#include "GpuParticleCompute.h"

#include <cmath>
#include <cstring>
#include <glm/gtc/type_ptr.hpp>

#ifndef XUO_HEADLESS_UNIT_TEST
#include <common/logging/logging.h>
#endif

namespace {

static constexpr float kMaxPackedSizePx = 256.0f;
static constexpr float kMaxPackedEmissive = 32.0f;
static constexpr float kDepthBounceSurfaceThickness = 32.0f;
static constexpr float kDepthBounceClearance = 0.05f;
static constexpr float kTwoPi = 6.28318530718f;

static inline float ClampF(float v, float lo, float hi)
{
    if (v < lo)
    {
        return lo;
    }
    if (v > hi)
    {
        return hi;
    }
    return v;
}

static inline uint32_t FloatToUnorm8(float v)
{
    const float c = ClampF(v, 0.0f, 1.0f);
    return static_cast<uint32_t>(c * 255.0f + 0.5f) & 0xFFu;
}

static inline uint32_t FloatToUnorm16(float v, float maxVal)
{
    const float c = ClampF(v / maxVal, 0.0f, 1.0f);
    return static_cast<uint32_t>(c * 65535.0f + 0.5f) & 0xFFFFu;
}

// Must match ParticleSimUniforms in shaders/particles_sim.metal byte-for-byte.
struct ParticleSimGpuUniforms
{
    float viewProj[16];
    float timeAndDepth[4]; // x = dt, y = simTime, z = nearZ, w = farZ
    uint32_t counts[4];    // x = maxParticles, y = spawnCount, z = spawnStartSlot, w = clearPoolFlag
    float flags[4];        // x = hasDepthTex (1 or 0), y = 0, z = 0, w = 0
};

// Must match ParticleRenderUniforms in shaders/particles_render.metal byte-for-byte.
struct ParticleRenderGpuUniforms
{
    float viewProj[16];
    float targetSizeAndInv[4]; // xy = (width, height), zw = (1/width, 1/height)
    float depthParams[4];      // x = nearZ, y = farZ, z = softFadeWorldUnits, w = enableSoftDepthFade
    float flags[4];            // x = hasHardwareDepth (1 or 0), y = simTime, z = logicalToTargetScale, w = 0
};

} // namespace

uint32_t GpuParticle_PackUnorm4x8(float r, float g, float b, float a)
{
    return (FloatToUnorm8(r)) | (FloatToUnorm8(g) << 8u) | (FloatToUnorm8(b) << 16u) |
           (FloatToUnorm8(a) << 24u);
}

void GpuParticle_UnpackUnorm4x8(uint32_t packed, float outRgba[4])
{
    outRgba[0] = float(packed & 0xFFu) * (1.0f / 255.0f);
    outRgba[1] = float((packed >> 8u) & 0xFFu) * (1.0f / 255.0f);
    outRgba[2] = float((packed >> 16u) & 0xFFu) * (1.0f / 255.0f);
    outRgba[3] = float((packed >> 24u) & 0xFFu) * (1.0f / 255.0f);
}

uint32_t GpuParticle_PackSizes(float sizeStartPx, float sizeEndPx)
{
    const uint32_t lo = FloatToUnorm16(sizeStartPx, kMaxPackedSizePx);
    const uint32_t hi = FloatToUnorm16(sizeEndPx, kMaxPackedSizePx);
    return lo | (hi << 16u);
}

void GpuParticle_UnpackSizes(uint32_t packed, float &outSizeStartPx, float &outSizeEndPx)
{
    outSizeStartPx = float(packed & 0xFFFFu) * (kMaxPackedSizePx / 65535.0f);
    outSizeEndPx = float((packed >> 16u) & 0xFFFFu) * (kMaxPackedSizePx / 65535.0f);
}

uint32_t GpuParticle_PackEmissiveAndFlags(float emissiveBoost, uint32_t flags)
{
    const uint32_t lo = FloatToUnorm16(emissiveBoost, kMaxPackedEmissive);
    return lo | ((flags & 0xFFFFu) << 16u);
}

void GpuParticle_UnpackEmissiveAndFlags(
    uint32_t packed, float &outEmissiveBoost, uint32_t &outFlags)
{
    outEmissiveBoost = float(packed & 0xFFFFu) * (kMaxPackedEmissive / 65535.0f);
    outFlags = (packed >> 16u) & 0xFFFFu;
}

GpuParticleRecord GpuParticle_MakeRecord(const GpuParticleSpawnParams &params)
{
    GpuParticleRecord rec = {};
    rec.posAndAge[0] = params.worldX;
    rec.posAndAge[1] = params.worldY;
    rec.posAndAge[2] = params.worldZ;
    rec.posAndAge[3] = 0.0f;

    rec.velAndMaxLife[0] = params.velX;
    rec.velAndMaxLife[1] = params.velY;
    rec.velAndMaxLife[2] = params.velZ;
    rec.velAndMaxLife[3] = (params.lifetime > 0.0f) ? params.lifetime : 0.0f;

    if ((params.flags & kGpuParticleFlag_OrbitalMoth) != 0u)
    {
        // Orbital lantern moths pack bounded Lissajous/elliptical parameters directly:
        //   [0]=orbitRx (px), [1]=orbitRy (px), [2]=signedOmega (rad/s), [3]=startPhase (rad).
        rec.physicsParams[0] = params.gravityZ;
        rec.physicsParams[1] = params.drag;
        rec.physicsParams[2] = params.restitution;
        rec.physicsParams[3] = params.friction;
    }
    else
    {
        rec.physicsParams[0] = params.gravityZ;
        rec.physicsParams[1] = ClampF(params.drag, 0.0f, 32.0f);
        rec.physicsParams[2] = ClampF(params.restitution, 0.0f, 1.0f);
        rec.physicsParams[3] = ClampF(params.friction, 0.0f, 1.0f);
    }

    rec.visualPacked[0] = GpuParticle_PackUnorm4x8(
        params.colorStart[0], params.colorStart[1], params.colorStart[2], params.colorStart[3]);
    rec.visualPacked[1] = GpuParticle_PackUnorm4x8(
        params.colorEnd[0], params.colorEnd[1], params.colorEnd[2], params.colorEnd[3]);
    rec.visualPacked[2] = GpuParticle_PackSizes(params.sizeStart, params.sizeEnd);
    rec.visualPacked[3] = GpuParticle_PackEmissiveAndFlags(params.emissiveBoost, params.flags);
    return rec;
}

float GpuParticle_WorldZToDepthZO(float worldZ, float nearZ, float farZ)
{
    const float span = farZ - nearZ;
    if (std::fabs(span) < 1e-4f)
    {
        return 0.5f;
    }
    return ClampF((-worldZ - nearZ) / span, 0.0f, 1.0f);
}

float GpuParticle_DepthZOToWorldZ(float depthZO, float nearZ, float farZ)
{
    const float d = ClampF(depthZO, 0.0f, 1.0f);
    return -nearZ - d * (farZ - nearZ);
}

WorldFixtureAnchor GpuParticle_ResolveWorldFixtureAnchor(
    uint16_t graphic,
    uint8_t lightId,
    uint8_t lightKind,
    float spriteWidthPx,
    float spriteHeightPx)
{
    (void)spriteWidthPx;
    WorldFixtureAnchor out = {};

    // Only world static/item lights emit persistent fixture ambient VFX (spells emit via spell bursts).
    if (lightKind != 0u)
    {
        return out;
    }

    // Architectural window & doorway light shafts (lightId 3..14) must not spawn sparks or moths.
    if (lightId >= 3u && lightId <= 14u)
    {
        return out;
    }

    auto applySpriteHeightAnchor = [&](float defaultH, float fTop) {
        const float h = (spriteHeightPx > 12.0f) ? spriteHeightPx : defaultH;
        // CrossUO DrawStaticArt: drawTop = DrawY - (H - 20), drawBottom = DrawY + 20.
        out.offsetY = 20.0f - h * (1.0f - fTop);
        out.elevationAboveBasePx = h * (1.0f - fTop);
    };

    // 1. Enclosed Glass Street Lampposts (0x0B20..0x0B25):
    //    Measured 1x glass crown sits ~22-26% from top (~74-78 px above base -> offsetY ~ -55..-58 px).
    if (graphic >= 0x0B20u && graphic <= 0x0B25u)
    {
        out.archetype = WorldFixtureArchetype::EnclosedLantern;
        const bool isWidePost = (graphic >= 0x0B24u);
        const bool isMidVariant = (graphic == 0x0B22u || graphic == 0x0B23u);
        const float defaultH = isWidePost ? 103.0f : 100.0f;
        const float fTop = isMidVariant ? 0.22f : (isWidePost ? 0.26f : 0.25f);
        applySpriteHeightAnchor(defaultH, fTop);
        out.offsetX = (graphic == 0x0B20u || graphic == 0x0B21u) ? -1.5f : -0.6f;
        out.spawnRadiusX = 9.0f;
        out.spawnRadiusY = 5.0f;
        out.emitRateScale = 1.0f;
        out.isCompactFixture = false;
        return out;
    }

    // 2. Hanging / Wall / Standing Glass Lanterns (0x0A15..0x0A25):
    //    Measured 0x0A15..0x0A17 1x=44x44: glass center at fTop=0.36 -> offsetY=-8.2, offsetX=+8.3.
    if (graphic >= 0x0A15u && graphic <= 0x0A25u)
    {
        out.archetype = WorldFixtureArchetype::EnclosedLantern;
        applySpriteHeightAnchor(44.0f, 0.36f);
        if (graphic <= 0x0A19u)
        {
            out.offsetX = 8.3f;
        }
        else if (graphic <= 0x0A1Eu)
        {
            out.offsetX = -8.3f;
        }
        else
        {
            out.offsetX = 0.0f;
        }
        out.spawnRadiusX = 5.5f;
        out.spawnRadiusY = 3.5f;
        out.emitRateScale = 0.65f;
        out.isCompactFixture = true;
        return out;
    }

    // 3. Wall Candle Sconces (0x09FB..0x0A04):
    //    Measured 0x09FD/0x09FE/0x0A02 1x=44x44: candle flame tip sits at ~17% from top -> offsetY=-16.5.
    if (graphic >= 0x09FBu && graphic <= 0x0A04u)
    {
        out.archetype = WorldFixtureArchetype::Candle;
        applySpriteHeightAnchor(44.0f, 0.17f);
        out.offsetX = (graphic <= 0x09FFu) ? -3.0f : 1.0f;
        out.spawnRadiusX = 2.0f;
        out.spawnRadiusY = 1.5f;
        out.emitRateScale = 0.70f;
        out.isCompactFixture = true;
        return out;
    }

    // 4. Wall Torches & Handheld/Standing Torches (0x0A05..0x0A0E, 0x0A12..0x0A14, 0x0F6B):
    //    Measured 0x0A07/0x0A0C 1x=44x44: roaring flame sits at 20% from top -> offsetY=-15.2.
    if ((graphic >= 0x0A05u && graphic <= 0x0A0Eu) ||
        (graphic >= 0x0A12u && graphic <= 0x0A14u) || graphic == 0x0F6Bu)
    {
        out.archetype = WorldFixtureArchetype::OpenFire;
        const bool isWallTorch = (graphic >= 0x0A05u && graphic <= 0x0A0Eu);
        applySpriteHeightAnchor(isWallTorch ? 44.0f : 34.0f, 0.20f);
        if (isWallTorch)
        {
            out.offsetX = (graphic <= 0x0A09u) ? 2.5f : -4.5f;
        }
        out.spawnRadiusX = 3.5f;
        out.spawnRadiusY = 2.5f;
        out.emitRateScale = 0.90f;
        out.isCompactFixture = true;
        return out;
    }

    // 5. Candles & Candelabras:
    //    Small tabletop candles (0x0A0F..0x0A11, 0x0A28, 0x142C..0x1437, 0x1849..0x185A)
    //    vs standing/multi-arm candelabras (0x0A26, 0x0A27, 0x0A29, 0x0B1A..0x0B1F, 0x0B26..0x0B28).
    if ((graphic >= 0x0A0Fu && graphic <= 0x0A11u) || graphic == 0x0A28u ||
        (graphic >= 0x142Cu && graphic <= 0x1437u) ||
        (graphic >= 0x1849u && graphic <= 0x185Au))
    {
        out.archetype = WorldFixtureArchetype::Candle;
        applySpriteHeightAnchor(22.0f, 0.22f);
        out.offsetX = 0.0f;
        out.spawnRadiusX = 1.8f;
        out.spawnRadiusY = 1.2f;
        out.emitRateScale = 0.55f;
        out.isCompactFixture = true;
        return out;
    }
    if (graphic == 0x0A26u || graphic == 0x0A27u || graphic == 0x0A29u ||
        (graphic >= 0x0B1Au && graphic <= 0x0B1Fu) ||
        (graphic >= 0x0B26u && graphic <= 0x0B28u))
    {
        out.archetype = WorldFixtureArchetype::Candle;
        const bool isTallCandelabra = (graphic >= 0x0B1Au && graphic <= 0x0B28u);
        applySpriteHeightAnchor(isTallCandelabra ? 58.0f : 42.0f, 0.14f);
        out.offsetX = -0.8f;
        out.spawnRadiusX = 4.5f;
        out.spawnRadiusY = 1.8f;
        out.emitRateScale = 0.75f;
        out.isCompactFixture = true;
        return out;
    }

    // 6. Standing & Pedestal Braziers (0x0E31..0x0E33, 0x19AA..0x19BB, 0x1F2B):
    //    Measured: 0x19AA (44x92, fTop=0.12 -> -61 px), 0x0E31 (25x49, fTop=0.20 -> -19.2 px),
    //    0x19BB (44x30, fTop=0.30 -> -1.0 px).
    if ((graphic >= 0x0E31u && graphic <= 0x0E33u) ||
        (graphic >= 0x19AAu && graphic <= 0x19BBu) || graphic == 0x1F2Bu)
    {
        out.archetype = WorldFixtureArchetype::OpenFire;
        if (graphic == 0x19AAu)
        {
            applySpriteHeightAnchor(92.0f, 0.12f);
            out.offsetX = 0.8f;
            out.emitRateScale = 1.35f;
        }
        else if (graphic >= 0x19ABu && graphic <= 0x19BBu)
        {
            applySpriteHeightAnchor(30.0f, 0.30f);
            out.emitRateScale = 1.15f;
        }
        else
        {
            applySpriteHeightAnchor(49.0f, 0.20f);
            out.offsetX = -0.4f;
            out.emitRateScale = 1.25f;
        }
        out.spawnRadiusX = 6.5f;
        out.spawnRadiusY = 3.0f;
        out.isCompactFixture = false;
        return out;
    }

    // 7. Campfires & Fire Pits (0x0DE1..0x0DEA, 0x0FAC):
    //    Measured 0x0DE3 1x=44x27: flames sit at fTop=0.36 -> offsetY=+2.7 px.
    if ((graphic >= 0x0DE1u && graphic <= 0x0DEAu) || graphic == 0x0FACu)
    {
        out.archetype = WorldFixtureArchetype::OpenFire;
        applySpriteHeightAnchor(27.0f, 0.36f);
        out.offsetX = 0.6f;
        out.spawnRadiusX = 7.5f;
        out.spawnRadiusY = 3.5f;
        out.emitRateScale = 1.35f;
        out.isCompactFixture = false;
        return out;
    }

    // 8. Stone & Brick Fireplaces (0x0475..0x048E, 0x0935..0x096C):
    //    Measured 0x0953 1x=22x84: hearth flames sit inside lower arch at fTop=0.68 -> offsetY=-6.9 px.
    if ((graphic >= 0x0475u && graphic <= 0x048Eu) ||
        (graphic >= 0x0935u && graphic <= 0x096Cu))
    {
        out.archetype = WorldFixtureArchetype::OpenFire;
        applySpriteHeightAnchor(84.0f, 0.68f);
        out.offsetX = 4.5f;
        out.spawnRadiusX = 6.0f;
        out.spawnRadiusY = 4.0f;
        out.emitRateScale = 1.15f;
        out.isCompactFixture = false;
        return out;
    }

    // 9. Forges & Lava/Fire Tiles (0x0FB1, 0x197A..0x19A9, 0x12EE..0x134D, 0x343B..0x346C, 0x3547..0x354C):
    if (graphic == 0x0FB1u || (graphic >= 0x197Au && graphic <= 0x19A9u) ||
        (graphic >= 0x12EEu && graphic <= 0x134Du) ||
        (graphic >= 0x343Bu && graphic <= 0x346Cu) ||
        (graphic >= 0x3547u && graphic <= 0x354Cu))
    {
        out.archetype = WorldFixtureArchetype::OpenFire;
        const bool isForge = (graphic == 0x0FB1u || (graphic >= 0x197Au && graphic <= 0x19A9u));
        applySpriteHeightAnchor(isForge ? 48.0f : 44.0f, isForge ? 0.35f : 0.45f);
        out.spawnRadiusX = 7.0f;
        out.spawnRadiusY = 3.5f;
        out.emitRateScale = 1.20f;
        out.isCompactFixture = false;
        return out;
    }

    // 10. Moongates & Arcane Portals (0x0F6C, 0x0DDA, 0x1FD4, 0x1FE7, 0x373A..0x3779):
    //     Measured 0x0F6C 1x=44x109: glowing portal core centered at fTop=0.40 -> offsetY=-45.4 px.
    if (graphic == 0x0F6Cu || graphic == 0x0DDAu || graphic == 0x1FD4u || graphic == 0x1FE7u ||
        (graphic >= 0x373Au && graphic <= 0x3779u))
    {
        out.archetype = WorldFixtureArchetype::ArcanePortal;
        applySpriteHeightAnchor(109.0f, 0.40f);
        out.offsetX = -0.8f;
        out.spawnRadiusX = 11.0f;
        out.spawnRadiusY = 22.0f;
        out.emitRateScale = 1.50f;
        out.isCompactFixture = false;
        return out;
    }

    // 11. Magic Fields: Fire Field (OpenFire) vs Energy/Paralyze/Poison Fields (ArcanePortal).
    if (graphic >= 0x398Cu && graphic <= 0x399Fu)
    {
        out.archetype = WorldFixtureArchetype::OpenFire;
        applySpriteHeightAnchor(56.0f, 0.45f);
        out.spawnRadiusX = 9.0f;
        out.spawnRadiusY = 10.0f;
        out.emitRateScale = 1.15f;
        out.isCompactFixture = false;
        return out;
    }
    if ((graphic >= 0x3914u && graphic <= 0x3929u) ||
        (graphic >= 0x3946u && graphic <= 0x3964u) ||
        (graphic >= 0x3967u && graphic <= 0x397Au))
    {
        out.archetype = WorldFixtureArchetype::ArcanePortal;
        applySpriteHeightAnchor(56.0f, 0.45f);
        out.spawnRadiusX = 9.0f;
        out.spawnRadiusY = 10.0f;
        out.emitRateScale = 1.15f;
        out.isCompactFixture = false;
        return out;
    }

    // Fallback for unrecognized world light fixtures: gentle restrained wick shimmer near upper crown.
    if (graphic != 0u)
    {
        out.archetype = WorldFixtureArchetype::Candle;
        applySpriteHeightAnchor(44.0f, 0.28f);
        out.spawnRadiusX = 3.0f;
        out.spawnRadiusY = 2.0f;
        out.emitRateScale = 0.45f;
        out.isCompactFixture = true;
    }
    return out;
}

GpuParticlePhysicsStepResult GpuParticle_StepPhysicsWithDepthBounce(
    GpuParticleRecord &particle, float dt, float surfaceDepthZO, float nearZ, float farZ)
{
    GpuParticlePhysicsStepResult res = {};
    const float maxLife = particle.velAndMaxLife[3];
    if (maxLife <= 0.0f)
    {
        return res;
    }

    const float safeDt = ClampF(dt, 0.0f, 0.1f);
    const float prevAge = particle.posAndAge[3];
    const float nextAge = prevAge + safeDt;
    particle.posAndAge[3] = nextAge;
    if (nextAge >= maxLife)
    {
        particle.velAndMaxLife[3] = 0.0f;
        res.alive = false;
        return res;
    }

    const uint32_t flags = (particle.visualPacked[3] >> 16u) & 0xFFFFu;
    if ((flags & kGpuParticleFlag_OrbitalMoth) != 0u)
    {
        // Exact CPU mirror of particles_sim.metal orbital lantern-moth midpoint integration.
        const float rx = particle.physicsParams[0];
        const float ry = particle.physicsParams[1];
        const float omega = particle.physicsParams[2];
        const float phi = particle.physicsParams[3];
        const float tMid = prevAge + 0.5f * safeDt;
        const float omegaY = omega;
        const float phiY = phi + 0.52f;

        const float vx = -rx * omega * std::sin(omega * tMid + phi) +
                         std::cos(tMid * 7.8f + phi * 3.1f) * 2.4f;
        const float vy = ry * omegaY * std::cos(omegaY * tMid + phiY) +
                         std::sin(tMid * 9.4f + phi * 2.3f) * 1.6f;
        const float vz = -0.28f * omega * std::sin(omega * tMid + phi);

        particle.posAndAge[0] += vx * safeDt;
        particle.posAndAge[1] += vy * safeDt;
        particle.posAndAge[2] += vz * safeDt;
        particle.velAndMaxLife[0] = vx;
        particle.velAndMaxLife[1] = vy;
        particle.velAndMaxLife[2] = vz;
        res.alive = true;
        return res;
    }

    const float gravityZ = particle.physicsParams[0];
    const float drag = ClampF(particle.physicsParams[1], 0.0f, 32.0f);
    const float restitution = ClampF(particle.physicsParams[2], 0.0f, 1.0f);
    const float friction = ClampF(particle.physicsParams[3], 0.0f, 1.0f);

    float vx = particle.velAndMaxLife[0];
    float vy = particle.velAndMaxLife[1];
    float vz = particle.velAndMaxLife[2] + gravityZ * safeDt;

    const float dragFactor = ClampF(1.0f - drag * safeDt, 0.0f, 1.0f);
    vx *= dragFactor;
    vy *= dragFactor;
    vz *= dragFactor;

    const float prevZ = particle.posAndAge[2];
    float nextX = particle.posAndAge[0] + vx * safeDt;
    float nextY = particle.posAndAge[1] + vy * safeDt;
    float nextZ = prevZ + vz * safeDt;

    const bool bounceEnabled = (flags & kGpuParticleFlag_DepthBounce) != 0u;
    if (bounceEnabled && surfaceDepthZO > 0.0001f && surfaceDepthZO < 0.9999f)
    {
        const float surfaceZ = GpuParticle_DepthZOToWorldZ(surfaceDepthZO, nearZ, farZ);
        if (vz < 0.0f && nextZ <= surfaceZ && prevZ >= (surfaceZ - kDepthBounceSurfaceThickness))
        {
            nextZ = surfaceZ + kDepthBounceClearance;
            vz = -vz * restitution;
            const float tangentialDamp = 1.0f - friction;
            vx *= tangentialDamp;
            vy *= tangentialDamp;
            res.bounced = true;
        }
    }

    particle.posAndAge[0] = nextX;
    particle.posAndAge[1] = nextY;
    particle.posAndAge[2] = nextZ;
    particle.velAndMaxLife[0] = vx;
    particle.velAndMaxLife[1] = vy;
    particle.velAndMaxLife[2] = vz;

    res.alive = true;
    return res;
}

uint64_t GpuParticle_ComputeActiveVramBytes()
{
    const uint64_t particlePoolBytes = uint64_t(kMaxGpuParticles) * sizeof(GpuParticleRecord);
    const uint64_t spawnGpuBytes = uint64_t(kMaxGpuSpawnsPerFrame) * sizeof(GpuParticleRecord);
    const uint64_t spawnTransferBytes =
        uint64_t(kMaxGpuSpawnsPerFrame) * sizeof(GpuParticleRecord);
    const uint64_t aliveIndexBytes = uint64_t(kMaxGpuParticles) * sizeof(uint32_t);
    const uint64_t indirectDrawBytes = sizeof(SDL_GPUIndirectDrawCommand);
    const uint64_t fallbackDepthBytes = 4ull;
    return particlePoolBytes + spawnGpuBytes + spawnTransferBytes + aliveIndexBytes +
           indirectDrawBytes + fallbackDepthBytes;
}

GpuParticleCompute::GpuParticleCompute()
    : m_device(nullptr)
    , m_spawnPipeline(nullptr)
    , m_resetIndirectPipeline(nullptr)
    , m_simPipeline(nullptr)
    , m_renderPipeline(nullptr)
    , m_particleBuffer(nullptr)
    , m_spawnBuffer(nullptr)
    , m_aliveIndexBuffer(nullptr)
    , m_indirectDrawBuffer(nullptr)
    , m_spawnTransferBuffer(nullptr)
    , m_fallbackDepthTex(nullptr)
    , m_nearestSampler(nullptr)
    , m_colorTargetFormat(SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT)
    , m_depthTargetFormat(SDL_GPU_TEXTUREFORMAT_INVALID)
    , m_hasHardwareDepthTarget(false)
    , m_initialized(false)
    , m_allocated(false)
    , m_allocatedBytes(0ull)
    , m_rngState(0xA341316Cu)
    , m_simTimeSeconds(0.0f)
    , m_worldFixtureTick(0u)
    , m_pendingSpawnCount(0u)
    , m_ringCursor(0u)
    , m_uploadedSpawnCount(0u)
    , m_uploadedStartSlot(0u)
    , m_needsInitialPoolClear(true)
    , m_activeLightCount(0u)
{
    memset(m_worldFixtureAccum, 0, sizeof(m_worldFixtureAccum));
    memset(m_pendingSpawns, 0, sizeof(m_pendingSpawns));
    memset(m_lightSlots, 0, sizeof(m_lightSlots));
    memset(m_activeLights, 0, sizeof(m_activeLights));
}

GpuParticleCompute::~GpuParticleCompute()
{
    m_device = nullptr;
    m_spawnPipeline = nullptr;
    m_resetIndirectPipeline = nullptr;
    m_simPipeline = nullptr;
    m_renderPipeline = nullptr;
    m_particleBuffer = nullptr;
    m_spawnBuffer = nullptr;
    m_aliveIndexBuffer = nullptr;
    m_indirectDrawBuffer = nullptr;
    m_spawnTransferBuffer = nullptr;
    m_fallbackDepthTex = nullptr;
    m_nearestSampler = nullptr;
    m_initialized = false;
    m_allocated = false;
    m_allocatedBytes = 0ull;
}

bool GpuParticleCompute::Init(
    SDL_GPUDevice *device,
    const uint8_t *simMetallibData,
    size_t simMetallibSize,
    const uint8_t *renderMetallibData,
    size_t renderMetallibSize,
    SDL_GPUTextureFormat colorTargetFormat,
    SDL_GPUTextureFormat depthTargetFormat)
{
    if (m_initialized)
    {
        return true;
    }
    if (device == nullptr)
    {
        return false;
    }

    m_device = device;
    m_colorTargetFormat = colorTargetFormat;
    m_depthTargetFormat = depthTargetFormat;
    m_hasHardwareDepthTarget = (depthTargetFormat != SDL_GPU_TEXTUREFORMAT_INVALID);

#ifndef XUO_HEADLESS_UNIT_TEST
    if (simMetallibData == nullptr || simMetallibSize == 0u || renderMetallibData == nullptr ||
        renderMetallibSize == 0u)
    {
        Warning(Renderer, "GpuParticleCompute::Init: missing offline metallib bytecode");
        return false;
    }

    const SDL_GPUShaderFormat supported = SDL_GetGPUShaderFormats(device);
    if ((supported & SDL_GPU_SHADERFORMAT_METALLIB) == 0u)
    {
        Warning(
            Renderer,
            "GpuParticleCompute::Init: SDL_GPU device does not advertise METALLIB format (0x%x)",
            supported);
        return false;
    }

    // 1. Compute pipeline: particles_spawn_cs
    {
        SDL_GPUComputePipelineCreateInfo info = {};
        info.code = simMetallibData;
        info.code_size = simMetallibSize;
        info.entrypoint = "particles_spawn_cs";
        info.format = SDL_GPU_SHADERFORMAT_METALLIB;
        info.num_samplers = 0u;
        info.num_readonly_storage_textures = 0u;
        info.num_readonly_storage_buffers = 1u;  // [[buffer(1)]] spawnDescs
        info.num_readwrite_storage_textures = 0u;
        info.num_readwrite_storage_buffers = 1u; // [[buffer(2)]] particles
        info.num_uniform_buffers = 1u;           // [[buffer(0)]] ParticleSimUniforms
        info.threadcount_x = 64u;
        info.threadcount_y = 1u;
        info.threadcount_z = 1u;

        m_spawnPipeline = SDL_CreateGPUComputePipeline(device, &info);
        if (m_spawnPipeline == nullptr)
        {
            Error(
                Renderer,
                "GpuParticleCompute: SDL_CreateGPUComputePipeline(particles_spawn_cs) failed: %s",
                SDL_GetError());
            Shutdown(device);
            return false;
        }
    }

    // 2. Compute pipeline: particles_reset_indirect_cs
    {
        SDL_GPUComputePipelineCreateInfo info = {};
        info.code = simMetallibData;
        info.code_size = simMetallibSize;
        info.entrypoint = "particles_reset_indirect_cs";
        info.format = SDL_GPU_SHADERFORMAT_METALLIB;
        info.num_samplers = 0u;
        info.num_readonly_storage_textures = 0u;
        info.num_readonly_storage_buffers = 0u;
        info.num_readwrite_storage_textures = 0u;
        info.num_readwrite_storage_buffers = 1u; // [[buffer(0)]] indirectArgs
        info.num_uniform_buffers = 0u;
        info.threadcount_x = 1u;
        info.threadcount_y = 1u;
        info.threadcount_z = 1u;

        m_resetIndirectPipeline = SDL_CreateGPUComputePipeline(device, &info);
        if (m_resetIndirectPipeline == nullptr)
        {
            Error(
                Renderer,
                "GpuParticleCompute: SDL_CreateGPUComputePipeline(particles_reset_indirect_cs) "
                "failed: %s",
                SDL_GetError());
            Shutdown(device);
            return false;
        }
    }

    // 3. Compute pipeline: particles_sim_cs
    {
        SDL_GPUComputePipelineCreateInfo info = {};
        info.code = simMetallibData;
        info.code_size = simMetallibSize;
        info.entrypoint = "particles_sim_cs";
        info.format = SDL_GPU_SHADERFORMAT_METALLIB;
        info.num_samplers = 1u;                  // [[texture(0)]]/[[sampler(0)]] D32_FLOAT depth
        info.num_readonly_storage_textures = 0u;
        info.num_readonly_storage_buffers = 0u;
        info.num_readwrite_storage_textures = 0u;
        info.num_readwrite_storage_buffers = 3u; // [1]=particles, [2]=aliveIndices, [3]=indirectArgs
        info.num_uniform_buffers = 1u;           // [[buffer(0)]] ParticleSimUniforms
        info.threadcount_x = 64u;
        info.threadcount_y = 1u;
        info.threadcount_z = 1u;

        m_simPipeline = SDL_CreateGPUComputePipeline(device, &info);
        if (m_simPipeline == nullptr)
        {
            Error(
                Renderer,
                "GpuParticleCompute: SDL_CreateGPUComputePipeline(particles_sim_cs) failed: %s",
                SDL_GetError());
            Shutdown(device);
            return false;
        }
    }

    // 4. Graphics pipeline: particles_vs + particles_fs (procedural instanced quads via indirect)
    SDL_GPUShader *vs = nullptr;
    SDL_GPUShader *fs = nullptr;
    {
        SDL_GPUShaderCreateInfo vsInfo = {};
        vsInfo.code = renderMetallibData;
        vsInfo.code_size = renderMetallibSize;
        vsInfo.entrypoint = "particles_vs";
        vsInfo.format = SDL_GPU_SHADERFORMAT_METALLIB;
        vsInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
        vsInfo.num_samplers = 0u;
        vsInfo.num_storage_textures = 0u;
        vsInfo.num_storage_buffers = 2u; // [[buffer(1)]] particles, [[buffer(2)]] aliveIndices
        vsInfo.num_uniform_buffers = 1u; // [[buffer(0)]] ParticleRenderUniforms
        vs = SDL_CreateGPUShader(device, &vsInfo);

        SDL_GPUShaderCreateInfo fsInfo = {};
        fsInfo.code = renderMetallibData;
        fsInfo.code_size = renderMetallibSize;
        fsInfo.entrypoint = "particles_fs";
        fsInfo.format = SDL_GPU_SHADERFORMAT_METALLIB;
        fsInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
        fsInfo.num_samplers = 1u;        // [[texture(0)]]/[[sampler(0)]] D32_FLOAT depth
        fsInfo.num_storage_textures = 0u;
        fsInfo.num_storage_buffers = 0u;
        fsInfo.num_uniform_buffers = 1u; // [[buffer(0)]] ParticleRenderUniforms
        fs = SDL_CreateGPUShader(device, &fsInfo);

        if (vs == nullptr || fs == nullptr)
        {
            Error(
                Renderer,
                "GpuParticleCompute: SDL_CreateGPUShader(particles_vs/fs) failed: %s",
                SDL_GetError());
            if (vs != nullptr)
            {
                SDL_ReleaseGPUShader(device, vs);
            }
            if (fs != nullptr)
            {
                SDL_ReleaseGPUShader(device, fs);
            }
            Shutdown(device);
            return false;
        }

        SDL_GPUColorTargetDescription colorDesc = {};
        colorDesc.format = colorTargetFormat;
        colorDesc.blend_state.enable_blend = true;
        // Premultiplied-alpha blend: additive particles emit (rgb*a, 0.0), alpha particles emit (rgb*a, a).
        colorDesc.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        colorDesc.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        colorDesc.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
        colorDesc.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        colorDesc.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        colorDesc.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
        colorDesc.blend_state.color_write_mask = 0xFu;

        SDL_GPUGraphicsPipelineCreateInfo pipeInfo = {};
        pipeInfo.vertex_shader = vs;
        pipeInfo.fragment_shader = fs;
        pipeInfo.vertex_input_state.num_vertex_buffers = 0u;
        pipeInfo.vertex_input_state.num_vertex_attributes = 0u;
        pipeInfo.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        pipeInfo.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
        pipeInfo.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
        pipeInfo.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
        pipeInfo.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;

        pipeInfo.depth_stencil_state.enable_depth_test = m_hasHardwareDepthTarget;
        pipeInfo.depth_stencil_state.enable_depth_write = false;
        pipeInfo.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;

        pipeInfo.target_info.color_target_descriptions = &colorDesc;
        pipeInfo.target_info.num_color_targets = 1u;
        pipeInfo.target_info.has_depth_stencil_target = m_hasHardwareDepthTarget;
        pipeInfo.target_info.depth_stencil_format =
            m_hasHardwareDepthTarget ? depthTargetFormat : SDL_GPU_TEXTUREFORMAT_D32_FLOAT;

        m_renderPipeline = SDL_CreateGPUGraphicsPipeline(device, &pipeInfo);
        SDL_ReleaseGPUShader(device, vs);
        SDL_ReleaseGPUShader(device, fs);

        if (m_renderPipeline == nullptr)
        {
            Error(
                Renderer,
                "GpuParticleCompute: SDL_CreateGPUGraphicsPipeline failed: %s",
                SDL_GetError());
            Shutdown(device);
            return false;
        }
    }

    m_initialized = true;
    Info(
        Renderer,
        "MOD-042 GpuParticleCompute initialized (sim=%zu B, render=%zu B, max=%u particles)",
        simMetallibSize,
        renderMetallibSize,
        kMaxGpuParticles);
    return true;
#else
    (void)simMetallibData;
    (void)simMetallibSize;
    (void)renderMetallibData;
    (void)renderMetallibSize;
    m_initialized = true;
    return true;
#endif
}

void GpuParticleCompute::Shutdown(SDL_GPUDevice *device)
{
    SDL_GPUDevice *dev = (device != nullptr) ? device : m_device;
    Release(dev);

#ifndef XUO_HEADLESS_UNIT_TEST
    if (dev != nullptr)
    {
        if (m_spawnPipeline != nullptr)
        {
            SDL_ReleaseGPUComputePipeline(dev, m_spawnPipeline);
        }
        if (m_resetIndirectPipeline != nullptr)
        {
            SDL_ReleaseGPUComputePipeline(dev, m_resetIndirectPipeline);
        }
        if (m_simPipeline != nullptr)
        {
            SDL_ReleaseGPUComputePipeline(dev, m_simPipeline);
        }
        if (m_renderPipeline != nullptr)
        {
            SDL_ReleaseGPUGraphicsPipeline(dev, m_renderPipeline);
        }
    }
#endif

    m_spawnPipeline = nullptr;
    m_resetIndirectPipeline = nullptr;
    m_simPipeline = nullptr;
    m_renderPipeline = nullptr;
    m_device = nullptr;
    m_initialized = false;
    m_hasHardwareDepthTarget = false;
}

bool GpuParticleCompute::EnsureAllocated(SDL_GPUDevice *device, int rendererTier)
{
    SDL_GPUDevice *dev = (device != nullptr) ? device : m_device;
    if (rendererTier != kDioramaRendererTierB_Diorama || dev == nullptr)
    {
        Release(dev);
        return false;
    }

    if (m_allocated)
    {
        return true;
    }

#ifndef XUO_HEADLESS_UNIT_TEST
    const uint32_t particlePoolBytes = uint32_t(kMaxGpuParticles * sizeof(GpuParticleRecord));
    const uint32_t spawnBytes = uint32_t(kMaxGpuSpawnsPerFrame * sizeof(GpuParticleRecord));
    const uint32_t aliveBytes = uint32_t(kMaxGpuParticles * sizeof(uint32_t));
    const uint32_t indirectBytes = uint32_t(sizeof(SDL_GPUIndirectDrawCommand));

    {
        SDL_GPUBufferCreateInfo info = {};
        info.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE |
                     SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ |
                     SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ;
        info.size = particlePoolBytes;
        m_particleBuffer = SDL_CreateGPUBuffer(dev, &info);
    }
    {
        SDL_GPUBufferCreateInfo info = {};
        info.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ;
        info.size = spawnBytes;
        m_spawnBuffer = SDL_CreateGPUBuffer(dev, &info);
    }
    {
        SDL_GPUBufferCreateInfo info = {};
        info.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE |
                     SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ;
        info.size = aliveBytes;
        m_aliveIndexBuffer = SDL_CreateGPUBuffer(dev, &info);
    }
    {
        SDL_GPUBufferCreateInfo info = {};
        info.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_BUFFERUSAGE_INDIRECT;
        info.size = indirectBytes;
        m_indirectDrawBuffer = SDL_CreateGPUBuffer(dev, &info);
    }
    {
        SDL_GPUTransferBufferCreateInfo info = {};
        info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        info.size = spawnBytes;
        m_spawnTransferBuffer = SDL_CreateGPUTransferBuffer(dev, &info);
    }
    {
        SDL_GPUTextureCreateInfo texInfo = {};
        texInfo.type = SDL_GPU_TEXTURETYPE_2D;
        texInfo.format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
        texInfo.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
        texInfo.width = 1u;
        texInfo.height = 1u;
        texInfo.layer_count_or_depth = 1u;
        texInfo.num_levels = 1u;
        texInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;
        m_fallbackDepthTex = SDL_CreateGPUTexture(dev, &texInfo);
    }
    {
        SDL_GPUSamplerCreateInfo sampInfo = {};
        sampInfo.min_filter = SDL_GPU_FILTER_NEAREST;
        sampInfo.mag_filter = SDL_GPU_FILTER_NEAREST;
        sampInfo.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        sampInfo.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        sampInfo.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        sampInfo.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        m_nearestSampler = SDL_CreateGPUSampler(dev, &sampInfo);
    }

    if (m_particleBuffer == nullptr || m_spawnBuffer == nullptr || m_aliveIndexBuffer == nullptr ||
        m_indirectDrawBuffer == nullptr || m_spawnTransferBuffer == nullptr ||
        m_fallbackDepthTex == nullptr || m_nearestSampler == nullptr)
    {
        Error(
            Renderer,
            "GpuParticleCompute::EnsureAllocated: failed to allocate GPU buffers: %s",
            SDL_GetError());
        Release(dev);
        return false;
    }
#endif

    m_allocated = true;
    m_allocatedBytes = GpuParticle_ComputeActiveVramBytes();
    m_needsInitialPoolClear = true;
    m_pendingSpawnCount = 0u;
    m_uploadedSpawnCount = 0u;
    return true;
}

void GpuParticleCompute::Release(SDL_GPUDevice *device)
{
    SDL_GPUDevice *dev = (device != nullptr) ? device : m_device;

#ifndef XUO_HEADLESS_UNIT_TEST
    if (dev != nullptr)
    {
        if (m_particleBuffer != nullptr)
        {
            SDL_ReleaseGPUBuffer(dev, m_particleBuffer);
        }
        if (m_spawnBuffer != nullptr)
        {
            SDL_ReleaseGPUBuffer(dev, m_spawnBuffer);
        }
        if (m_aliveIndexBuffer != nullptr)
        {
            SDL_ReleaseGPUBuffer(dev, m_aliveIndexBuffer);
        }
        if (m_indirectDrawBuffer != nullptr)
        {
            SDL_ReleaseGPUBuffer(dev, m_indirectDrawBuffer);
        }
        if (m_spawnTransferBuffer != nullptr)
        {
            SDL_ReleaseGPUTransferBuffer(dev, m_spawnTransferBuffer);
        }
        if (m_fallbackDepthTex != nullptr)
        {
            SDL_ReleaseGPUTexture(dev, m_fallbackDepthTex);
        }
        if (m_nearestSampler != nullptr)
        {
            SDL_ReleaseGPUSampler(dev, m_nearestSampler);
        }
    }
#else
    (void)dev;
#endif

    m_particleBuffer = nullptr;
    m_spawnBuffer = nullptr;
    m_aliveIndexBuffer = nullptr;
    m_indirectDrawBuffer = nullptr;
    m_spawnTransferBuffer = nullptr;
    m_fallbackDepthTex = nullptr;
    m_nearestSampler = nullptr;
    m_allocated = false;
    m_allocatedBytes = 0ull;
    m_pendingSpawnCount = 0u;
    m_ringCursor = 0u;
    m_uploadedSpawnCount = 0u;
    m_uploadedStartSlot = 0u;
    m_needsInitialPoolClear = true;
    m_activeLightCount = 0u;
    m_worldFixtureTick = 0u;
    memset(m_worldFixtureAccum, 0, sizeof(m_worldFixtureAccum));
    memset(m_lightSlots, 0, sizeof(m_lightSlots));
    memset(m_activeLights, 0, sizeof(m_activeLights));
}

void GpuParticleCompute::SetRandomSeed(uint32_t seed)
{
    m_rngState = (seed != 0u) ? seed : 0xA341316Cu;
}

float GpuParticleCompute::NextRand01()
{
    // xorshift32: zero heap allocation, fast, deterministic.
    uint32_t x = m_rngState;
    x ^= x << 13u;
    x ^= x >> 17u;
    x ^= x << 5u;
    m_rngState = x;
    return float(x & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

float GpuParticleCompute::NextRandRange(float minVal, float maxVal)
{
    return minVal + (maxVal - minVal) * NextRand01();
}

bool GpuParticleCompute::EmitRaw(const GpuParticleSpawnParams &params)
{
    if (m_pendingSpawnCount >= kMaxGpuSpawnsPerFrame)
    {
        return false;
    }
    m_pendingSpawns[m_pendingSpawnCount++] = GpuParticle_MakeRecord(params);
    return true;
}

uint32_t GpuParticleCompute::EmitPreset(
    GpuParticlePreset preset,
    float worldX,
    float worldY,
    float worldZ,
    uint32_t count,
    bool emitLight)
{
    uint32_t emitted = 0u;
    for (uint32_t i = 0u; i < count && m_pendingSpawnCount < kMaxGpuSpawnsPerFrame; ++i)
    {
        GpuParticleSpawnParams p = {};
        const float angle = NextRandRange(0.0f, kTwoPi);
        const float ca = std::cos(angle);
        const float sa = std::sin(angle);

        switch (preset)
        {
            case GpuParticlePreset::FireballEmbers:
            {
                const float speed = NextRandRange(40.0f, 150.0f);
                p.worldX = worldX + NextRandRange(-8.0f, 8.0f);
                p.worldY = worldY + NextRandRange(-8.0f, 8.0f);
                p.worldZ = worldZ + NextRandRange(-4.0f, 12.0f);
                p.velX = ca * speed;
                p.velY = sa * speed - NextRandRange(18.0f, 55.0f);
                p.velZ = NextRandRange(40.0f, 140.0f);
                p.gravityZ = -260.0f;
                p.drag = 0.65f;
                p.restitution = 0.50f;
                p.friction = 0.25f;
                p.colorStart[0] = 1.0f;
                p.colorStart[1] = 0.85f;
                p.colorStart[2] = 0.30f;
                p.colorStart[3] = 1.0f;
                p.colorEnd[0] = 0.90f;
                p.colorEnd[1] = 0.14f;
                p.colorEnd[2] = 0.02f;
                p.colorEnd[3] = 0.0f;
                p.sizeStart = NextRandRange(4.0f, 8.0f);
                p.sizeEnd = 1.0f;
                p.lifetime = NextRandRange(0.45f, 1.15f);
                p.emissiveBoost = 4.0f;
                p.flags = kGpuParticleFlag_AdditiveBlend | kGpuParticleFlag_DepthBounce |
                          kGpuParticleFlag_VelocityStreak;
                break;
            }
            case GpuParticlePreset::FlamestrikeColumn:
            {
                const float r = NextRandRange(0.0f, 18.0f);
                p.worldX = worldX + ca * r;
                p.worldY = worldY + sa * r;
                p.worldZ = worldZ + NextRandRange(0.0f, 24.0f);
                p.velX = ca * NextRandRange(10.0f, 55.0f);
                p.velY = sa * NextRandRange(10.0f, 35.0f) - NextRandRange(85.0f, 190.0f);
                p.velZ = NextRandRange(90.0f, 210.0f);
                p.gravityZ = -180.0f;
                p.drag = 0.90f;
                p.restitution = 0.35f;
                p.friction = 0.35f;
                p.colorStart[0] = 1.0f;
                p.colorStart[1] = 0.92f;
                p.colorStart[2] = 0.45f;
                p.colorStart[3] = 1.0f;
                p.colorEnd[0] = 0.95f;
                p.colorEnd[1] = 0.20f;
                p.colorEnd[2] = 0.03f;
                p.colorEnd[3] = 0.0f;
                p.sizeStart = NextRandRange(7.0f, 14.0f);
                p.sizeEnd = 2.5f;
                p.lifetime = NextRandRange(0.55f, 1.35f);
                p.emissiveBoost = 5.5f;
                p.flags = kGpuParticleFlag_AdditiveBlend | kGpuParticleFlag_DepthBounce |
                          kGpuParticleFlag_Turbulence;
                break;
            }
            case GpuParticlePreset::EnergyBoltSparks:
            {
                const float speed = NextRandRange(90.0f, 240.0f);
                p.worldX = worldX + NextRandRange(-6.0f, 6.0f);
                p.worldY = worldY + NextRandRange(-6.0f, 6.0f);
                p.worldZ = worldZ + NextRandRange(-4.0f, 10.0f);
                p.velX = ca * speed;
                p.velY = sa * speed;
                p.velZ = NextRandRange(-40.0f, 120.0f);
                p.gravityZ = -210.0f;
                p.drag = 1.10f;
                p.restitution = 0.65f;
                p.friction = 0.15f;
                p.colorStart[0] = 0.72f;
                p.colorStart[1] = 0.88f;
                p.colorStart[2] = 1.0f;
                p.colorStart[3] = 1.0f;
                p.colorEnd[0] = 0.55f;
                p.colorEnd[1] = 0.22f;
                p.colorEnd[2] = 1.0f;
                p.colorEnd[3] = 0.0f;
                p.sizeStart = NextRandRange(3.0f, 6.0f);
                p.sizeEnd = 1.0f;
                p.lifetime = NextRandRange(0.25f, 0.70f);
                p.emissiveBoost = 6.0f;
                p.flags = kGpuParticleFlag_AdditiveBlend | kGpuParticleFlag_DepthBounce |
                          kGpuParticleFlag_VelocityStreak;
                break;
            }
            case GpuParticlePreset::PoisonMist:
            {
                const float r = NextRandRange(0.0f, 22.0f);
                p.worldX = worldX + ca * r;
                p.worldY = worldY + sa * r;
                p.worldZ = worldZ + NextRandRange(0.0f, 16.0f);
                p.velX = ca * NextRandRange(6.0f, 22.0f);
                p.velY = sa * NextRandRange(6.0f, 22.0f);
                p.velZ = NextRandRange(8.0f, 24.0f);
                p.gravityZ = 10.0f;
                p.drag = 1.40f;
                p.restitution = 0.0f;
                p.friction = 0.50f;
                p.colorStart[0] = 0.22f;
                p.colorStart[1] = 0.78f;
                p.colorStart[2] = 0.18f;
                p.colorStart[3] = 0.55f;
                p.colorEnd[0] = 0.10f;
                p.colorEnd[1] = 0.35f;
                p.colorEnd[2] = 0.08f;
                p.colorEnd[3] = 0.0f;
                p.sizeStart = NextRandRange(14.0f, 24.0f);
                p.sizeEnd = NextRandRange(28.0f, 44.0f);
                p.lifetime = NextRandRange(1.20f, 2.40f);
                p.emissiveBoost = 1.25f;
                p.flags = kGpuParticleFlag_Turbulence;
                break;
            }
            case GpuParticlePreset::HealBlessMotes:
            {
                const float r = NextRandRange(4.0f, 20.0f);
                p.worldX = worldX + ca * r;
                p.worldY = worldY + sa * r;
                p.worldZ = worldZ + NextRandRange(0.0f, 10.0f);
                p.velX = -sa * NextRandRange(12.0f, 30.0f);
                p.velY = ca * NextRandRange(6.0f, 16.0f) - NextRandRange(30.0f, 70.0f);
                p.velZ = NextRandRange(35.0f, 85.0f);
                p.gravityZ = 25.0f;
                p.drag = 0.50f;
                p.restitution = 0.0f;
                p.friction = 0.0f;
                p.colorStart[0] = 1.0f;
                p.colorStart[1] = 0.96f;
                p.colorStart[2] = 0.65f;
                p.colorStart[3] = 1.0f;
                p.colorEnd[0] = 0.55f;
                p.colorEnd[1] = 0.85f;
                p.colorEnd[2] = 1.0f;
                p.colorEnd[3] = 0.0f;
                p.sizeStart = NextRandRange(3.5f, 6.5f);
                p.sizeEnd = 1.0f;
                p.lifetime = NextRandRange(0.70f, 1.40f);
                p.emissiveBoost = 3.5f;
                p.flags = kGpuParticleFlag_AdditiveBlend | kGpuParticleFlag_Turbulence;
                break;
            }
            case GpuParticlePreset::TorchBrazierSparks:
            {
                // Crisp velocity-stretched incandescent ember sparks rising through curl turbulence
                // with physical blackbody thermal cooling (white-gold core -> amber -> crimson tail).
                p.worldX = worldX + NextRandRange(-5.0f, 5.0f);
                p.worldY = worldY + NextRandRange(-3.0f, 3.0f);
                p.worldZ = worldZ + NextRandRange(0.0f, 0.25f);
                p.velX = NextRandRange(-18.0f, 18.0f);
                p.velY = -NextRandRange(28.0f, 68.0f);
                p.velZ = NextRandRange(0.0f, 0.08f);
                p.gravityZ = 0.0f;
                p.drag = 0.72f;
                p.restitution = 0.20f;
                p.friction = 0.25f;
                p.colorStart[0] = 1.00f;
                p.colorStart[1] = 0.90f;
                p.colorStart[2] = 0.56f;
                p.colorStart[3] = 0.95f;
                p.colorEnd[0] = 0.85f;
                p.colorEnd[1] = 0.16f;
                p.colorEnd[2] = 0.02f;
                p.colorEnd[3] = 0.0f;
                p.sizeStart = NextRandRange(2.0f, 3.6f);
                p.sizeEnd = 0.9f;
                p.lifetime = NextRandRange(0.55f, 1.25f);
                p.emissiveBoost = 3.6f;
                p.flags = kGpuParticleFlag_AdditiveBlend | kGpuParticleFlag_VelocityStreak |
                          kGpuParticleFlag_Turbulence | kGpuParticleFlag_ThermalCool;
                break;
            }
            case GpuParticlePreset::LanternMoths:
            {
                // Delicate nocturnal lantern moths & fine golden air motes orbiting the glass crown
                // along bounded harmonic Lissajous/elliptical trajectories (never the shaft or base).
                const float rx = NextRandRange(6.5f, 14.5f);
                const float ry = NextRandRange(3.2f, 7.8f);
                const float dir = (NextRand01() < 0.5f) ? -1.0f : 1.0f;
                const float omega = dir * NextRandRange(1.55f, 3.10f);
                const float phi = angle;
                const float phiY = phi + 0.52f;
                p.worldX = worldX + rx * std::cos(phi);
                p.worldY = worldY + ry * std::sin(phiY);
                p.worldZ = worldZ + 0.28f * std::cos(phi);
                p.velX = -rx * omega * std::sin(phi);
                p.velY = ry * omega * std::cos(phiY);
                p.velZ = 0.0f;
                // Pack orbital parameters directly into physicsParams[0..3] via OrbitalMoth flag.
                p.gravityZ = rx;
                p.drag = ry;
                p.restitution = omega;
                p.friction = phi;
                p.colorStart[0] = 1.00f;
                p.colorStart[1] = 0.93f;
                p.colorStart[2] = 0.68f;
                p.colorStart[3] = 0.88f;
                p.colorEnd[0] = 0.96f;
                p.colorEnd[1] = 0.78f;
                p.colorEnd[2] = 0.42f;
                p.colorEnd[3] = 0.72f;
                const float sz = NextRandRange(2.4f, 4.2f);
                p.sizeStart = sz;
                p.sizeEnd = sz * 0.92f;
                p.lifetime = NextRandRange(2.20f, 4.10f);
                p.emissiveBoost = 1.75f;
                p.flags = kGpuParticleFlag_OrbitalMoth | kGpuParticleFlag_AdditiveBlend;
                break;
            }
            case GpuParticlePreset::HeatSmokeWisps:
            {
                // Silky, low-opacity expanding warm heat/smoke wisps curling gently above open fires.
                p.worldX = worldX + NextRandRange(-5.0f, 5.0f);
                p.worldY = worldY - NextRandRange(2.0f, 6.0f);
                p.worldZ = worldZ - 0.12f;
                p.velX = NextRandRange(-7.0f, 7.0f);
                p.velY = -NextRandRange(12.0f, 24.0f);
                p.velZ = 0.0f;
                p.gravityZ = 0.0f;
                p.drag = 0.55f;
                p.restitution = 0.0f;
                p.friction = 0.0f;
                p.colorStart[0] = 0.56f;
                p.colorStart[1] = 0.42f;
                p.colorStart[2] = 0.30f;
                p.colorStart[3] = NextRandRange(0.11f, 0.17f);
                p.colorEnd[0] = 0.24f;
                p.colorEnd[1] = 0.23f;
                p.colorEnd[2] = 0.26f;
                p.colorEnd[3] = 0.0f;
                p.sizeStart = NextRandRange(5.5f, 8.5f);
                p.sizeEnd = NextRandRange(17.0f, 26.0f);
                p.lifetime = NextRandRange(1.25f, 2.20f);
                p.emissiveBoost = 1.0f;
                p.flags = kGpuParticleFlag_SoftSmoke | kGpuParticleFlag_Turbulence;
                break;
            }
            case GpuParticlePreset::CandleWickMotes:
            {
                // Serene, minimal tiny warm micro-shimmer rising gently off candle/candelabra wicks.
                p.worldX = worldX + NextRandRange(-2.0f, 2.0f);
                p.worldY = worldY + NextRandRange(-1.5f, 1.0f);
                p.worldZ = worldZ + 0.05f;
                p.velX = NextRandRange(-3.5f, 3.5f);
                p.velY = -NextRandRange(9.0f, 18.0f);
                p.velZ = 0.0f;
                p.gravityZ = 0.0f;
                p.drag = 1.15f;
                p.restitution = 0.0f;
                p.friction = 0.0f;
                p.colorStart[0] = 1.00f;
                p.colorStart[1] = 0.88f;
                p.colorStart[2] = 0.52f;
                p.colorStart[3] = 0.62f;
                p.colorEnd[0] = 0.96f;
                p.colorEnd[1] = 0.62f;
                p.colorEnd[2] = 0.20f;
                p.colorEnd[3] = 0.0f;
                p.sizeStart = NextRandRange(1.4f, 2.3f);
                p.sizeEnd = 0.7f;
                p.lifetime = NextRandRange(0.55f, 1.00f);
                p.emissiveBoost = 1.85f;
                p.flags = kGpuParticleFlag_AdditiveBlend | kGpuParticleFlag_Turbulence;
                break;
            }
            case GpuParticlePreset::ArcaneMoongateWisps:
            {
                // Ethereal upward-spiraling diamond-spark arcane motes (cyan/violet/starlight-gold).
                const float r = NextRandRange(3.0f, 13.0f);
                p.worldX = worldX + ca * r;
                p.worldY = worldY + NextRandRange(-16.0f, 16.0f);
                p.worldZ = worldZ + 0.15f;
                p.velX = -sa * NextRandRange(8.0f, 20.0f);
                p.velY = -NextRandRange(16.0f, 38.0f);
                p.velZ = 0.0f;
                p.gravityZ = 0.0f;
                p.drag = 0.60f;
                p.restitution = 0.0f;
                p.friction = 0.0f;
                const bool goldAccent = (NextRand01() < 0.22f);
                p.colorStart[0] = goldAccent ? 1.00f : 0.48f;
                p.colorStart[1] = goldAccent ? 0.92f : 0.84f;
                p.colorStart[2] = goldAccent ? 0.62f : 1.00f;
                p.colorStart[3] = 0.92f;
                p.colorEnd[0] = 0.68f;
                p.colorEnd[1] = 0.36f;
                p.colorEnd[2] = 1.00f;
                p.colorEnd[3] = 0.0f;
                p.sizeStart = NextRandRange(3.0f, 5.2f);
                p.sizeEnd = 1.0f;
                p.lifetime = NextRandRange(0.95f, 1.85f);
                p.emissiveBoost = 3.2f;
                p.flags = kGpuParticleFlag_AdditiveBlend | kGpuParticleFlag_ArcaneDiamond |
                          kGpuParticleFlag_Turbulence;
                break;
            }
            case GpuParticlePreset::WeatherRain:
            {
                p.worldX = worldX + NextRandRange(-240.0f, 240.0f);
                p.worldY = worldY + NextRandRange(-180.0f, 180.0f);
                p.worldZ = worldZ + NextRandRange(140.0f, 260.0f);
                p.velX = NextRandRange(-55.0f, -35.0f);
                p.velY = NextRandRange(260.0f, 360.0f);
                p.velZ = NextRandRange(-360.0f, -280.0f);
                p.gravityZ = -120.0f;
                p.drag = 0.05f;
                p.restitution = 0.22f;
                p.friction = 0.45f;
                p.colorStart[0] = 0.68f;
                p.colorStart[1] = 0.80f;
                p.colorStart[2] = 0.96f;
                p.colorStart[3] = 0.55f;
                p.colorEnd[0] = 0.68f;
                p.colorEnd[1] = 0.80f;
                p.colorEnd[2] = 0.96f;
                p.colorEnd[3] = 0.0f;
                p.sizeStart = 2.0f;
                p.sizeEnd = 1.5f;
                p.lifetime = NextRandRange(0.75f, 1.25f);
                p.emissiveBoost = 1.15f;
                p.flags = kGpuParticleFlag_VelocityStreak | kGpuParticleFlag_DepthBounce;
                break;
            }
            case GpuParticlePreset::WeatherSnow:
            default:
            {
                p.worldX = worldX + NextRandRange(-260.0f, 260.0f);
                p.worldY = worldY + NextRandRange(-200.0f, 200.0f);
                p.worldZ = worldZ + NextRandRange(120.0f, 240.0f);
                p.velX = NextRandRange(-18.0f, 18.0f);
                p.velY = NextRandRange(32.0f, 65.0f);
                p.velZ = NextRandRange(-55.0f, -30.0f);
                p.gravityZ = -12.0f;
                p.drag = 0.35f;
                p.restitution = 0.05f;
                p.friction = 0.85f;
                p.colorStart[0] = 0.94f;
                p.colorStart[1] = 0.97f;
                p.colorStart[2] = 1.0f;
                p.colorStart[3] = 0.85f;
                p.colorEnd[0] = 0.90f;
                p.colorEnd[1] = 0.95f;
                p.colorEnd[2] = 1.0f;
                p.colorEnd[3] = 0.0f;
                p.sizeStart = NextRandRange(2.5f, 5.0f);
                p.sizeEnd = 1.5f;
                p.lifetime = NextRandRange(2.20f, 4.00f);
                p.emissiveBoost = 1.05f;
                p.flags = kGpuParticleFlag_Turbulence | kGpuParticleFlag_DepthBounce;
                break;
            }
        }

        if (!EmitRaw(p))
        {
            break;
        }
        ++emitted;
    }

    if (emitLight && emitted > 0u)
    {
        switch (preset)
        {
            case GpuParticlePreset::FireballEmbers:
                EmitPointLight(worldX, worldY, worldZ, 160.0f, 1.0f, 0.48f, 0.12f, 3.2f, 0.65f, 0.18f);
                break;
            case GpuParticlePreset::FlamestrikeColumn:
                EmitPointLight(worldX, worldY, worldZ + 16.0f, 220.0f, 1.0f, 0.56f, 0.16f, 4.5f, 1.10f, 0.22f);
                break;
            case GpuParticlePreset::EnergyBoltSparks:
                EmitPointLight(worldX, worldY, worldZ, 150.0f, 0.58f, 0.46f, 1.0f, 3.8f, 0.45f, 0.25f);
                break;
            case GpuParticlePreset::PoisonMist:
                EmitPointLight(worldX, worldY, worldZ, 120.0f, 0.25f, 0.90f, 0.20f, 1.4f, 1.60f, 0.08f);
                break;
            case GpuParticlePreset::HealBlessMotes:
                EmitPointLight(worldX, worldY, worldZ + 8.0f, 150.0f, 1.0f, 0.92f, 0.58f, 2.8f, 0.95f, 0.05f);
                break;
            case GpuParticlePreset::TorchBrazierSparks:
                EmitPointLight(worldX, worldY, worldZ, 110.0f, 1.0f, 0.55f, 0.16f, 1.8f, 0.40f, 0.15f);
                break;
            case GpuParticlePreset::LanternMoths:
            case GpuParticlePreset::HeatSmokeWisps:
            case GpuParticlePreset::CandleWickMotes:
            case GpuParticlePreset::ArcaneMoongateWisps:
            case GpuParticlePreset::WeatherRain:
            case GpuParticlePreset::WeatherSnow:
            default:
                break;
        }
    }

    return emitted;
}

uint32_t GpuParticleCompute::EmitWorldFixtureParticles(
    const GpuWorldFixtureLightInput *lights,
    uint32_t lightCount,
    const DioramaOrthoCameraState &cam,
    float worldDepthRef,
    float dtSec)
{
    if (lights == nullptr || lightCount == 0u || dtSec <= 0.0f)
    {
        return 0u;
    }

    const float safeDt = ClampF(dtSec, 0.0f, 0.1f);
    const float vpW = (cam.viewportWidth > 0) ? float(cam.viewportWidth) : 1280.0f;
    const float vpH = (cam.viewportHeight > 0) ? float(cam.viewportHeight) : 720.0f;
    const float s = (std::fabs(cam.sceneScale) > 1e-4f) ? cam.sceneScale : 1.0f;
    const float baseLeft = float(cam.viewportX);
    const float baseTop = float(cam.viewportY);
    const float right = baseLeft + vpW;
    const float bottom = baseTop + vpH;
    const float orthoRight = right * s;
    const float orthoLeft = baseLeft * s - (orthoRight - right);
    const float orthoBottom = bottom * s;
    const float orthoTop = baseTop * s - (orthoBottom - bottom);

    static constexpr uint32_t kMaxCategorized = 64u;
    uint32_t lanternIdx[kMaxCategorized];
    uint32_t fireIdx[kMaxCategorized];
    uint32_t candleIdx[kMaxCategorized];
    uint32_t arcaneIdx[kMaxCategorized];
    WorldFixtureAnchor lanternAnchor[kMaxCategorized];
    WorldFixtureAnchor fireAnchor[kMaxCategorized];
    WorldFixtureAnchor candleAnchor[kMaxCategorized];
    WorldFixtureAnchor arcaneAnchor[kMaxCategorized];
    uint32_t lanternCount = 0u;
    uint32_t fireCount = 0u;
    uint32_t candleCount = 0u;
    uint32_t arcaneCount = 0u;

    const uint32_t scanCount = (lightCount > 256u) ? 256u : lightCount;
    for (uint32_t i = 0u; i < scanCount; ++i)
    {
        const GpuWorldFixtureLightInput &lt = lights[i];
        const WorldFixtureAnchor anchor = GpuParticle_ResolveWorldFixtureAnchor(
            lt.graphic, lt.lightId, lt.lightKind, lt.spriteWidthPx, lt.spriteHeightPx);
        if (anchor.archetype == WorldFixtureArchetype::None)
        {
            continue;
        }

        // Cull against the resolved visual lantern/flame anchor (not tile base) so tall
        // lampposts near the bottom edge still emit moths around their visible glass crown.
        const float anchorScreenX = lt.screenX + anchor.offsetX;
        const float anchorScreenY = lt.screenY + anchor.offsetY;
        if (anchorScreenX < orthoLeft - 48.0f || anchorScreenX > orthoRight + 48.0f ||
            anchorScreenY < orthoTop - 48.0f || anchorScreenY > orthoBottom + 48.0f)
        {
            continue;
        }

        switch (anchor.archetype)
        {
            case WorldFixtureArchetype::EnclosedLantern:
                if (lanternCount < kMaxCategorized)
                {
                    lanternIdx[lanternCount] = i;
                    lanternAnchor[lanternCount] = anchor;
                    ++lanternCount;
                }
                break;
            case WorldFixtureArchetype::OpenFire:
                if (fireCount < kMaxCategorized)
                {
                    fireIdx[fireCount] = i;
                    fireAnchor[fireCount] = anchor;
                    ++fireCount;
                }
                break;
            case WorldFixtureArchetype::Candle:
                if (candleCount < kMaxCategorized)
                {
                    candleIdx[candleCount] = i;
                    candleAnchor[candleCount] = anchor;
                    ++candleCount;
                }
                break;
            case WorldFixtureArchetype::ArcanePortal:
                if (arcaneCount < kMaxCategorized)
                {
                    arcaneIdx[arcaneCount] = i;
                    arcaneAnchor[arcaneCount] = anchor;
                    ++arcaneCount;
                }
                break;
            case WorldFixtureArchetype::None:
            default:
                break;
        }
    }

    auto computeAnchorWorldPos = [&](const GpuWorldFixtureLightInput &lt,
                                     const WorldFixtureAnchor &anchor,
                                     float &outWx,
                                     float &outWy,
                                     float &outWz) {
        outWx = lt.screenX + cam.worldOriginPxX + anchor.offsetX;
        outWy = lt.screenY + cam.worldOriginPxY + anchor.offsetY;
        const float depthKey =
            float(int(lt.worldX) + int(lt.worldY)) +
            (127.0f + float(lt.worldZ) + anchor.elevationAboveBasePx * 0.25f) * 0.01f + 0.85f;
        outWz = depthKey - worldDepthRef;
    };

    uint32_t totalEmitted = 0u;
    ++m_worldFixtureTick;

    // 1. Enclosed Glass Street Lampposts & Hanging Lanterns -> delicate orbiting lantern moths.
    if (lanternCount > 0u)
    {
        const float rate = (lanternCount > 8u) ? 14.0f : (float(lanternCount) * 1.75f);
        m_worldFixtureAccum[0] += safeDt * rate;
        uint32_t toSpawn = uint32_t(m_worldFixtureAccum[0]);
        if (toSpawn > 4u)
        {
            toSpawn = 4u;
        }
        m_worldFixtureAccum[0] -= float(toSpawn);

        for (uint32_t n = 0u; n < toSpawn; ++n)
        {
            const uint32_t pick = (m_worldFixtureTick + n * 7u) % lanternCount;
            const GpuWorldFixtureLightInput &lt = lights[lanternIdx[pick]];
            const WorldFixtureAnchor &anc = lanternAnchor[pick];
            float wx = 0.0f;
            float wy = 0.0f;
            float wz = 0.0f;
            computeAnchorWorldPos(lt, anc, wx, wy, wz);

            const float radiusScale = anc.isCompactFixture ? 0.62f : 1.0f;
            const float rx = NextRandRange(6.5f, 14.5f) * radiusScale;
            const float ry = NextRandRange(3.2f, 7.6f) * radiusScale;
            const float dir = (NextRand01() < 0.5f) ? -1.0f : 1.0f;
            const float omega = dir * NextRandRange(1.55f, 3.10f);
            const float phi = NextRandRange(0.0f, kTwoPi);
            const float phiY = phi + 0.52f;

            GpuParticleSpawnParams p = {};
            p.worldX = wx + rx * std::cos(phi);
            p.worldY = wy + ry * std::sin(phiY);
            p.worldZ = wz + 0.25f * std::cos(phi);
            p.velX = -rx * omega * std::sin(phi);
            p.velY = ry * omega * std::cos(phiY);
            p.velZ = 0.0f;
            p.gravityZ = rx;
            p.drag = ry;
            p.restitution = omega;
            p.friction = phi;
            p.colorStart[0] = 1.00f;
            p.colorStart[1] = 0.94f;
            p.colorStart[2] = 0.72f;
            p.colorStart[3] = 0.88f;
            p.colorEnd[0] = 0.96f;
            p.colorEnd[1] = 0.80f;
            p.colorEnd[2] = 0.46f;
            p.colorEnd[3] = 0.72f;
            const float sz = NextRandRange(2.2f, 3.8f) * (anc.isCompactFixture ? 0.85f : 1.0f);
            p.sizeStart = sz;
            p.sizeEnd = sz * 0.90f;
            p.lifetime = NextRandRange(2.40f, 4.20f);
            p.emissiveBoost = 1.75f;
            p.flags = kGpuParticleFlag_OrbitalMoth | kGpuParticleFlag_AdditiveBlend;
            if (EmitRaw(p))
            {
                ++totalEmitted;
            }
        }
    }

    // 2. Open Fire Fixtures (Torches, Braziers, Campfires, Fireplaces, Forges) ->
    //    velocity-stretched incandescent ember sparks + delicate rising heat/smoke wisps.
    if (fireCount > 0u)
    {
        const float sparkRate = (fireCount > 8u) ? 24.0f : (float(fireCount) * 3.4f);
        m_worldFixtureAccum[1] += safeDt * sparkRate;
        uint32_t sparks = uint32_t(m_worldFixtureAccum[1]);
        if (sparks > 5u)
        {
            sparks = 5u;
        }
        m_worldFixtureAccum[1] -= float(sparks);

        for (uint32_t n = 0u; n < sparks; ++n)
        {
            const uint32_t pick = (m_worldFixtureTick + n * 5u) % fireCount;
            const GpuWorldFixtureLightInput &lt = lights[fireIdx[pick]];
            const WorldFixtureAnchor &anc = fireAnchor[pick];
            float wx = 0.0f;
            float wy = 0.0f;
            float wz = 0.0f;
            computeAnchorWorldPos(lt, anc, wx, wy, wz);

            GpuParticleSpawnParams p = {};
            p.worldX = wx + NextRandRange(-anc.spawnRadiusX, anc.spawnRadiusX);
            p.worldY = wy + NextRandRange(-anc.spawnRadiusY, anc.spawnRadiusY * 0.6f);
            p.worldZ = wz + NextRandRange(0.0f, 0.25f);
            p.velX = NextRandRange(-16.0f, 16.0f);
            p.velY = -NextRandRange(26.0f, 66.0f) * (anc.isCompactFixture ? 0.80f : 1.0f);
            p.velZ = NextRandRange(0.0f, 0.06f);
            p.gravityZ = 0.0f;
            p.drag = 0.72f;
            p.restitution = 0.0f;
            p.friction = 0.0f;
            p.colorStart[0] = 1.00f;
            p.colorStart[1] = 0.90f;
            p.colorStart[2] = 0.56f;
            p.colorStart[3] = 0.95f;
            p.colorEnd[0] = 0.85f;
            p.colorEnd[1] = 0.16f;
            p.colorEnd[2] = 0.02f;
            p.colorEnd[3] = 0.0f;
            p.sizeStart = NextRandRange(1.8f, 3.2f);
            p.sizeEnd = 0.8f;
            p.lifetime = NextRandRange(0.55f, 1.25f);
            p.emissiveBoost = 3.6f;
            p.flags = kGpuParticleFlag_AdditiveBlend | kGpuParticleFlag_VelocityStreak |
                      kGpuParticleFlag_Turbulence | kGpuParticleFlag_ThermalCool;
            if (EmitRaw(p))
            {
                ++totalEmitted;
            }
        }

        // Delicate rising heat wisps / warm smoke curls above open fires.
        const float smokeRate = (fireCount > 8u) ? 9.5f : (float(fireCount) * 1.35f);
        m_worldFixtureAccum[2] += safeDt * smokeRate;
        uint32_t wisps = uint32_t(m_worldFixtureAccum[2]);
        if (wisps > 2u)
        {
            wisps = 2u;
        }
        m_worldFixtureAccum[2] -= float(wisps);

        for (uint32_t n = 0u; n < wisps; ++n)
        {
            const uint32_t pick = (m_worldFixtureTick + n * 11u) % fireCount;
            const GpuWorldFixtureLightInput &lt = lights[fireIdx[pick]];
            const WorldFixtureAnchor &anc = fireAnchor[pick];
            float wx = 0.0f;
            float wy = 0.0f;
            float wz = 0.0f;
            computeAnchorWorldPos(lt, anc, wx, wy, wz);

            GpuParticleSpawnParams p = {};
            p.worldX = wx + NextRandRange(-anc.spawnRadiusX * 0.7f, anc.spawnRadiusX * 0.7f);
            p.worldY = wy - NextRandRange(2.0f, 6.0f);
            p.worldZ = wz - 0.15f;
            p.velX = NextRandRange(-6.0f, 6.0f);
            p.velY = -NextRandRange(12.0f, 22.0f);
            p.velZ = 0.0f;
            p.gravityZ = 0.0f;
            p.drag = 0.55f;
            p.colorStart[0] = 0.54f;
            p.colorStart[1] = 0.40f;
            p.colorStart[2] = 0.28f;
            p.colorStart[3] = anc.isCompactFixture ? 0.09f : 0.13f;
            p.colorEnd[0] = 0.24f;
            p.colorEnd[1] = 0.23f;
            p.colorEnd[2] = 0.26f;
            p.colorEnd[3] = 0.0f;
            p.sizeStart = anc.isCompactFixture ? NextRandRange(4.0f, 6.5f) : NextRandRange(6.0f, 9.0f);
            p.sizeEnd = anc.isCompactFixture ? NextRandRange(12.0f, 18.0f) : NextRandRange(18.0f, 26.0f);
            p.lifetime = NextRandRange(1.25f, 2.15f);
            p.emissiveBoost = 1.0f;
            p.flags = kGpuParticleFlag_SoftSmoke | kGpuParticleFlag_Turbulence;
            if (EmitRaw(p))
            {
                ++totalEmitted;
            }
        }
    }

    // 3. Candles & Candelabras -> minimal, serene warm wick micro-shimmer (never campfire sparks!).
    if (candleCount > 0u)
    {
        const float rate = (candleCount > 10u) ? 7.0f : (float(candleCount) * 0.85f);
        m_worldFixtureAccum[3] += safeDt * rate;
        uint32_t motes = uint32_t(m_worldFixtureAccum[3]);
        if (motes > 2u)
        {
            motes = 2u;
        }
        m_worldFixtureAccum[3] -= float(motes);

        for (uint32_t n = 0u; n < motes; ++n)
        {
            const uint32_t pick = (m_worldFixtureTick + n * 3u) % candleCount;
            const GpuWorldFixtureLightInput &lt = lights[candleIdx[pick]];
            const WorldFixtureAnchor &anc = candleAnchor[pick];
            float wx = 0.0f;
            float wy = 0.0f;
            float wz = 0.0f;
            computeAnchorWorldPos(lt, anc, wx, wy, wz);

            GpuParticleSpawnParams p = {};
            p.worldX = wx + NextRandRange(-anc.spawnRadiusX, anc.spawnRadiusX);
            p.worldY = wy + NextRandRange(-anc.spawnRadiusY, anc.spawnRadiusY * 0.5f);
            p.worldZ = wz + 0.08f;
            p.velX = NextRandRange(-3.0f, 3.0f);
            p.velY = -NextRandRange(8.0f, 16.0f);
            p.velZ = 0.0f;
            p.gravityZ = 0.0f;
            p.drag = 1.20f;
            p.colorStart[0] = 1.00f;
            p.colorStart[1] = 0.88f;
            p.colorStart[2] = 0.52f;
            p.colorStart[3] = 0.58f;
            p.colorEnd[0] = 0.96f;
            p.colorEnd[1] = 0.60f;
            p.colorEnd[2] = 0.22f;
            p.colorEnd[3] = 0.0f;
            p.sizeStart = NextRandRange(1.4f, 2.2f);
            p.sizeEnd = 0.7f;
            p.lifetime = NextRandRange(0.50f, 0.95f);
            p.emissiveBoost = 1.75f;
            p.flags = kGpuParticleFlag_AdditiveBlend | kGpuParticleFlag_Turbulence;
            if (EmitRaw(p))
            {
                ++totalEmitted;
            }
        }
    }

    // 4. Arcane Moongates & Magical Fields -> ethereal upward-spiraling diamond-spark motes.
    if (arcaneCount > 0u)
    {
        const float rate = (arcaneCount > 6u) ? 20.0f : (float(arcaneCount) * 4.5f);
        m_worldFixtureAccum[4] += safeDt * rate;
        uint32_t wisps = uint32_t(m_worldFixtureAccum[4]);
        if (wisps > 4u)
        {
            wisps = 4u;
        }
        m_worldFixtureAccum[4] -= float(wisps);

        for (uint32_t n = 0u; n < wisps; ++n)
        {
            const uint32_t pick = (m_worldFixtureTick + n * 9u) % arcaneCount;
            const GpuWorldFixtureLightInput &lt = lights[arcaneIdx[pick]];
            const WorldFixtureAnchor &anc = arcaneAnchor[pick];
            float wx = 0.0f;
            float wy = 0.0f;
            float wz = 0.0f;
            computeAnchorWorldPos(lt, anc, wx, wy, wz);

            const float ang = NextRandRange(0.0f, kTwoPi);
            const float ca = std::cos(ang);
            const float sa = std::sin(ang);
            const bool goldSpark = (NextRand01() < 0.20f);
            const float lr = ClampF(lt.r, 0.15f, 1.0f);
            const float lg = ClampF(lt.g, 0.15f, 1.0f);
            const float lb = ClampF(lt.b, 0.15f, 1.0f);

            GpuParticleSpawnParams p = {};
            p.worldX = wx + ca * NextRandRange(2.0f, anc.spawnRadiusX);
            p.worldY = wy + NextRandRange(-anc.spawnRadiusY, anc.spawnRadiusY);
            p.worldZ = wz + 0.18f;
            p.velX = -sa * NextRandRange(8.0f, 20.0f);
            p.velY = -NextRandRange(16.0f, 36.0f);
            p.velZ = 0.0f;
            p.gravityZ = 0.0f;
            p.drag = 0.60f;
            p.colorStart[0] = goldSpark ? 1.00f : ClampF(lr * 0.85f + 0.25f, 0.0f, 1.0f);
            p.colorStart[1] = goldSpark ? 0.92f : ClampF(lg * 0.85f + 0.25f, 0.0f, 1.0f);
            p.colorStart[2] = goldSpark ? 0.62f : ClampF(lb * 0.85f + 0.25f, 0.0f, 1.0f);
            p.colorStart[3] = 0.92f;
            p.colorEnd[0] = ClampF(lr * 0.70f + 0.30f, 0.0f, 1.0f);
            p.colorEnd[1] = ClampF(lg * 0.45f, 0.0f, 1.0f);
            p.colorEnd[2] = ClampF(lb * 0.95f + 0.15f, 0.0f, 1.0f);
            p.colorEnd[3] = 0.0f;
            p.sizeStart = NextRandRange(2.8f, 4.8f);
            p.sizeEnd = 1.0f;
            p.lifetime = NextRandRange(0.95f, 1.80f);
            p.emissiveBoost = 3.1f;
            p.flags = kGpuParticleFlag_AdditiveBlend | kGpuParticleFlag_ArcaneDiamond |
                      kGpuParticleFlag_Turbulence;
            if (EmitRaw(p))
            {
                ++totalEmitted;
            }
        }
    }

    return totalEmitted;
}

bool GpuParticleCompute::EmitPointLight(
    float worldX,
    float worldY,
    float worldZ,
    float radius,
    float r,
    float g,
    float b,
    float intensity,
    float lifetime,
    float flickerAmp)
{
    if (radius <= 0.0f || intensity <= 0.0f || lifetime <= 0.0f)
    {
        return false;
    }

    uint32_t chosenIdx = kMaxGpuParticleLights;
    bool foundFree = false;
    float lowestScore = 1e30f;
    for (uint32_t i = 0u; i < kMaxGpuParticleLights; ++i)
    {
        if (!m_lightSlots[i].active)
        {
            chosenIdx = i;
            foundFree = true;
            break;
        }
        const float remainFrac =
            ClampF(1.0f - (m_lightSlots[i].age / m_lightSlots[i].lifetime), 0.0f, 1.0f);
        const float score = m_lightSlots[i].baseIntensity * remainFrac * remainFrac;
        if (score < lowestScore)
        {
            lowestScore = score;
            chosenIdx = i;
        }
    }

    if (chosenIdx >= kMaxGpuParticleLights || (!foundFree && intensity <= lowestScore))
    {
        return false;
    }

    InternalLightSlot &slot = m_lightSlots[chosenIdx];
    slot.worldX = worldX;
    slot.worldY = worldY;
    slot.worldZ = worldZ;
    slot.radius = radius;
    slot.r = ClampF(r, 0.0f, 4.0f);
    slot.g = ClampF(g, 0.0f, 4.0f);
    slot.b = ClampF(b, 0.0f, 4.0f);
    slot.baseIntensity = intensity;
    slot.age = 0.0f;
    slot.lifetime = lifetime;
    slot.flickerPhase = NextRandRange(0.0f, kTwoPi);
    slot.flickerAmp = ClampF(flickerAmp, 0.0f, 0.5f);
    slot.active = true;
    return true;
}

void GpuParticleCompute::TickLights(float dt)
{
    const float safeDt = ClampF(dt, 0.0f, 0.25f);
    m_activeLightCount = 0u;

    for (uint32_t i = 0u; i < kMaxGpuParticleLights; ++i)
    {
        InternalLightSlot &slot = m_lightSlots[i];
        if (!slot.active)
        {
            continue;
        }

        slot.age += safeDt;
        if (slot.age >= slot.lifetime || slot.lifetime <= 0.0f)
        {
            slot.active = false;
            continue;
        }

        const float t = ClampF(slot.age / slot.lifetime, 0.0f, 1.0f);
        const float decay = (1.0f - t) * (1.0f - t);
        const float flicker =
            1.0f + slot.flickerAmp * std::sin(slot.age * 24.0f + slot.flickerPhase);
        const float curIntensity = slot.baseIntensity * decay * ClampF(flicker, 0.25f, 1.5f);
        if (curIntensity <= 1e-4f)
        {
            continue;
        }

        GpuParticleLightRecord &out = m_activeLights[m_activeLightCount++];
        out.worldX = slot.worldX;
        out.worldY = slot.worldY;
        out.worldZ = slot.worldZ;
        out.radius = slot.radius;
        out.r = slot.r;
        out.g = slot.g;
        out.b = slot.b;
        out.intensity = curIntensity;
    }
}

void GpuParticleCompute::ClearPendingSpawns()
{
    m_pendingSpawnCount = 0u;
}

bool GpuParticleCompute::UploadPendingSpawns(SDL_GPUCopyPass *copyPass)
{
    if (!m_allocated || copyPass == nullptr)
    {
        return false;
    }

    const uint32_t count = m_pendingSpawnCount;
    if (count == 0u)
    {
        // Preserve any previously uploaded (not yet simulated) batch on redundant empty calls.
        return true;
    }

#ifndef XUO_HEADLESS_UNIT_TEST
    if (m_device == nullptr || m_spawnTransferBuffer == nullptr || m_spawnBuffer == nullptr)
    {
        return false;
    }

    const uint32_t uploadBytes = uint32_t(count * sizeof(GpuParticleRecord));
    void *mapped = SDL_MapGPUTransferBuffer(m_device, m_spawnTransferBuffer, true);
    if (mapped == nullptr)
    {
        return false;
    }
    memcpy(mapped, m_pendingSpawns, uploadBytes);
    SDL_UnmapGPUTransferBuffer(m_device, m_spawnTransferBuffer);

    SDL_GPUTransferBufferLocation src = {};
    src.transfer_buffer = m_spawnTransferBuffer;
    src.offset = 0u;

    SDL_GPUBufferRegion dst = {};
    dst.buffer = m_spawnBuffer;
    dst.offset = 0u;
    dst.size = uploadBytes;

    SDL_UploadToGPUBuffer(copyPass, &src, &dst, true);
#endif

    m_uploadedSpawnCount = count;
    m_uploadedStartSlot = m_ringCursor;
    m_ringCursor = (m_ringCursor + count) % kMaxGpuParticles;
    m_pendingSpawnCount = 0u;
    return true;
}

bool GpuParticleCompute::UploadPendingSpawns(SDL_GPUCommandBuffer *cmdBuf)
{
    if (!m_allocated || cmdBuf == nullptr)
    {
        return false;
    }

    if (m_pendingSpawnCount == 0u)
    {
        // Preserve any previously uploaded (not yet simulated) batch on redundant empty calls.
        return true;
    }

#ifndef XUO_HEADLESS_UNIT_TEST
    SDL_GPUCopyPass *copyPass = SDL_BeginGPUCopyPass(cmdBuf);
    if (copyPass == nullptr)
    {
        return false;
    }
    const bool ok = UploadPendingSpawns(copyPass);
    SDL_EndGPUCopyPass(copyPass);
    return ok;
#else
    m_uploadedSpawnCount = m_pendingSpawnCount;
    m_uploadedStartSlot = m_ringCursor;
    m_ringCursor = (m_ringCursor + m_pendingSpawnCount) % kMaxGpuParticles;
    m_pendingSpawnCount = 0u;
    return true;
#endif
}

bool GpuParticleCompute::Simulate(
    SDL_GPUCommandBuffer *cmdBuf,
    const DioramaOrthoCameraState &cam,
    float dt,
    SDL_GPUTexture *depthTex,
    SDL_GPUSampler *depthSampler)
{
    if (!m_initialized || !m_allocated || cmdBuf == nullptr)
    {
        return false;
    }

    const float safeDt = ClampF(dt, 0.0f, 0.1f);
    const bool clearPoolNow = m_needsInitialPoolClear;
    const uint32_t spawnCount = m_uploadedSpawnCount;

#ifndef XUO_HEADLESS_UNIT_TEST
    if (m_spawnPipeline == nullptr || m_resetIndirectPipeline == nullptr ||
        m_simPipeline == nullptr || m_particleBuffer == nullptr || m_spawnBuffer == nullptr ||
        m_aliveIndexBuffer == nullptr || m_indirectDrawBuffer == nullptr)
    {
        return false;
    }

    const float nextSimTime = m_simTimeSeconds + safeDt;
    const glm::mat4 viewProj = DioramaMotion_BuildOrthoViewProj(cam);
    ParticleSimGpuUniforms u = {};
    memcpy(u.viewProj, glm::value_ptr(viewProj), sizeof(u.viewProj));
    u.timeAndDepth[0] = safeDt;
    u.timeAndDepth[1] = nextSimTime;
    u.timeAndDepth[2] = float(cam.nearZ);
    u.timeAndDepth[3] = (cam.farZ != cam.nearZ) ? float(cam.farZ) : float(cam.nearZ + 2048);
    u.counts[0] = kMaxGpuParticles;
    u.counts[1] = spawnCount;
    u.counts[2] = m_uploadedStartSlot;
    u.counts[3] = clearPoolNow ? 1u : 0u;
    const bool hasExternalDepth = (depthTex != nullptr && depthSampler != nullptr);
    u.flags[0] = hasExternalDepth ? 1.0f : 0.0f;

    // Pass 1: Spawn newly uploaded descriptors into the 100k ring buffer (if any).
    if (spawnCount > 0u)
    {
        SDL_GPUStorageBufferReadWriteBinding rwBuf = {};
        rwBuf.buffer = m_particleBuffer;
        rwBuf.cycle = false;

        SDL_GPUComputePass *pass = SDL_BeginGPUComputePass(cmdBuf, nullptr, 0u, &rwBuf, 1u);
        if (pass == nullptr)
        {
            return false;
        }
        SDL_BindGPUComputePipeline(pass, m_spawnPipeline);
        SDL_GPUBuffer *roBuf = m_spawnBuffer;
        SDL_BindGPUComputeStorageBuffers(pass, 0u, &roBuf, 1u);
        SDL_PushGPUComputeUniformData(cmdBuf, 0u, &u, uint32_t(sizeof(u)));
        SDL_DispatchGPUCompute(pass, (spawnCount + 63u) / 64u, 1u, 1u);
        SDL_EndGPUComputePass(pass);
    }

    // Pass 2: Reset SDL_GPUIndirectDrawCommand (num_vertices=6, num_instances=0, first_*=0).
    {
        SDL_GPUStorageBufferReadWriteBinding rwBuf = {};
        rwBuf.buffer = m_indirectDrawBuffer;
        rwBuf.cycle = false;

        SDL_GPUComputePass *pass = SDL_BeginGPUComputePass(cmdBuf, nullptr, 0u, &rwBuf, 1u);
        if (pass == nullptr)
        {
            return false;
        }
        SDL_BindGPUComputePipeline(pass, m_resetIndirectPipeline);
        SDL_DispatchGPUCompute(pass, 1u, 1u, 1u);
        SDL_EndGPUComputePass(pass);
    }

    // Pass 3: Simulate all 100,000 particles, bounce against D32_FLOAT depth, compact alive list.
    {
        SDL_GPUStorageBufferReadWriteBinding rwBufs[3] = {};
        rwBufs[0].buffer = m_particleBuffer;
        rwBufs[0].cycle = false;
        rwBufs[1].buffer = m_aliveIndexBuffer;
        rwBufs[1].cycle = false;
        rwBufs[2].buffer = m_indirectDrawBuffer;
        rwBufs[2].cycle = false;

        SDL_GPUComputePass *pass = SDL_BeginGPUComputePass(cmdBuf, nullptr, 0u, rwBufs, 3u);
        if (pass == nullptr)
        {
            return false;
        }
        SDL_BindGPUComputePipeline(pass, m_simPipeline);

        SDL_GPUTextureSamplerBinding depthBinding = {};
        depthBinding.texture = hasExternalDepth ? depthTex : m_fallbackDepthTex;
        depthBinding.sampler = hasExternalDepth ? depthSampler : m_nearestSampler;
        SDL_BindGPUComputeSamplers(pass, 0u, &depthBinding, 1u);

        SDL_PushGPUComputeUniformData(cmdBuf, 0u, &u, uint32_t(sizeof(u)));
        SDL_DispatchGPUCompute(pass, (kMaxGpuParticles + 63u) / 64u, 1u, 1u);
        SDL_EndGPUComputePass(pass);
    }
#else
    (void)cam;
    (void)depthTex;
    (void)depthSampler;
    (void)clearPoolNow;
    (void)spawnCount;
#endif

    // Commit state transitions only after all compute passes succeeded.
    m_simTimeSeconds += safeDt;
    m_needsInitialPoolClear = false;
    m_uploadedSpawnCount = 0u;
    return true;
}

bool GpuParticleCompute::Render(
    SDL_GPURenderPass *renderPass,
    SDL_GPUCommandBuffer *cmdBuf,
    const DioramaOrthoCameraState &cam,
    uint32_t targetWidth,
    uint32_t targetHeight,
    SDL_GPUTexture *depthTex,
    SDL_GPUSampler *depthSampler,
    float softFadeWorldUnits)
{
    if (!m_initialized || !m_allocated || renderPass == nullptr || cmdBuf == nullptr ||
        targetWidth == 0u || targetHeight == 0u)
    {
        return false;
    }

#ifndef XUO_HEADLESS_UNIT_TEST
    if (m_renderPipeline == nullptr || m_particleBuffer == nullptr ||
        m_aliveIndexBuffer == nullptr || m_indirectDrawBuffer == nullptr)
    {
        return false;
    }

    const glm::mat4 proj = DioramaMotion_BuildOrthoProjection(cam);
    const glm::mat4 viewProj = DioramaMotion_BuildOrthoViewProj(cam);
    const float orthoSpanX =
        (std::fabs(proj[0][0]) > 1e-6f) ? (2.0f / std::fabs(proj[0][0])) : float(targetWidth);
    const float logicalToTargetScale = ClampF(float(targetWidth) / orthoSpanX, 0.5f, 4.0f);
    const bool enableSoftFade = (depthTex != nullptr && depthSampler != nullptr);

    ParticleRenderGpuUniforms u = {};
    memcpy(u.viewProj, glm::value_ptr(viewProj), sizeof(u.viewProj));
    u.targetSizeAndInv[0] = float(targetWidth);
    u.targetSizeAndInv[1] = float(targetHeight);
    u.targetSizeAndInv[2] = 1.0f / float(targetWidth);
    u.targetSizeAndInv[3] = 1.0f / float(targetHeight);
    u.depthParams[0] = float(cam.nearZ);
    u.depthParams[1] = (cam.farZ != cam.nearZ) ? float(cam.farZ) : float(cam.nearZ + 2048);
    u.depthParams[2] = (softFadeWorldUnits > 1e-3f) ? softFadeWorldUnits : 24.0f;
    u.depthParams[3] = enableSoftFade ? 1.0f : 0.0f;
    u.flags[0] = m_hasHardwareDepthTarget ? 1.0f : 0.0f;
    u.flags[1] = m_simTimeSeconds;
    u.flags[2] = logicalToTargetScale;
    u.flags[3] = 0.0f;

    SDL_BindGPUGraphicsPipeline(renderPass, m_renderPipeline);

    SDL_GPUBuffer *vsStorageBufs[2] = { m_particleBuffer, m_aliveIndexBuffer };
    SDL_BindGPUVertexStorageBuffers(renderPass, 0u, vsStorageBufs, 2u);

    SDL_GPUTextureSamplerBinding fsDepthBinding = {};
    fsDepthBinding.texture = enableSoftFade ? depthTex : m_fallbackDepthTex;
    fsDepthBinding.sampler = enableSoftFade ? depthSampler : m_nearestSampler;
    SDL_BindGPUFragmentSamplers(renderPass, 0u, &fsDepthBinding, 1u);

    SDL_PushGPUVertexUniformData(cmdBuf, 0u, &u, uint32_t(sizeof(u)));
    SDL_PushGPUFragmentUniformData(cmdBuf, 0u, &u, uint32_t(sizeof(u)));

    SDL_DrawGPUPrimitivesIndirect(renderPass, m_indirectDrawBuffer, 0u, 1u);
#else
    (void)cam;
    (void)depthTex;
    (void)depthSampler;
    (void)softFadeWorldUnits;
#endif
    return true;
}
