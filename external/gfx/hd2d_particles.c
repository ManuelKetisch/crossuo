// SPDX-License-Identifier: AGPL-3.0-or-later

#include "hd2d_particles.h"
#include "gfx.h"
#include "glctx.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static hd2d_particle_pool_t s_global_pool;
static int s_global_pool_inited = 0;

static float hd2d_p_clampf(float v, float lo, float hi)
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

static uint32_t hd2d_p_next_rand(uint32_t *state)
{
    uint32_t x = (state != NULL && *state != 0u) ? *state : 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    if (state != NULL)
    {
        *state = (x != 0u) ? x : 0xA5A5A5A5u;
    }
    return x;
}

static float hd2d_p_rand01(uint32_t *state)
{
    return (float)(hd2d_p_next_rand(state) & 0x00FFFFFFu) / 16777216.0f;
}

int hd2d_particle_kind_is_additive(uint8_t kind)
{
    return (kind == (uint8_t)HD2D_PARTICLE_EMBER ||
            kind == (uint8_t)HD2D_PARTICLE_SPELL_SPARK ||
            kind == (uint8_t)HD2D_PARTICLE_LANTERN_MOTH ||
            kind == (uint8_t)HD2D_PARTICLE_CANDLE_SHIMMER ||
            kind == (uint8_t)HD2D_PARTICLE_ARCANE_MOTE)
               ? 1
               : 0;
}

static void hd2d_p_apply_sprite_anchor(
    hd2d_fixture_anchor_t *out, float sprite_h, float default_h, float f_top)
{
    const float h = (sprite_h > 12.0f) ? sprite_h : default_h;
    out->offset_y = 20.0f - h * (1.0f - f_top);
    out->elevation_above_base_px = h * (1.0f - f_top);
}

hd2d_fixture_anchor_t hd2d_particles_resolve_fixture_anchor(
    uint16_t graphic,
    uint8_t light_id,
    uint8_t light_kind,
    float sprite_width_px,
    float sprite_height_px)
{
    (void)sprite_width_px;
    hd2d_fixture_anchor_t out;
    memset(&out, 0, sizeof(out));

    if (light_kind != 0u || (light_id >= 3u && light_id <= 14u))
    {
        return out;
    }

    // 1. Enclosed Glass Street Lampposts (0x0B20..0x0B25):
    //    Glowing glass panes sit ~22-26% from top (~74-78 px above base -> offset_y ~ -55..-58 px).
    if (graphic >= 0x0B20u && graphic <= 0x0B25u)
    {
        const int is_wide = (graphic >= 0x0B24u);
        const int is_mid = (graphic == 0x0B22u || graphic == 0x0B23u);
        out.archetype = (uint8_t)HD2D_FIXTURE_ENCLOSED_LANTERN;
        out.is_compact = 0u;
        hd2d_p_apply_sprite_anchor(
            &out, sprite_height_px, is_wide ? 103.0f : 100.0f,
            is_mid ? 0.22f : (is_wide ? 0.26f : 0.25f));
        out.offset_x = (graphic == 0x0B20u || graphic == 0x0B21u) ? -1.5f : -0.6f;
        out.spawn_radius_x = 9.0f;
        out.spawn_radius_y = 5.0f;
        out.emit_rate_scale = 1.0f;
        return out;
    }

    // 2. Hanging / Wall / Standing Glass Lanterns (0x0A15..0x0A25):
    if (graphic >= 0x0A15u && graphic <= 0x0A25u)
    {
        out.archetype = (uint8_t)HD2D_FIXTURE_ENCLOSED_LANTERN;
        out.is_compact = 1u;
        hd2d_p_apply_sprite_anchor(&out, sprite_height_px, 44.0f, 0.36f);
        out.offset_x = (graphic <= 0x0A19u) ? 8.3f : ((graphic <= 0x0A1Eu) ? -8.3f : 0.0f);
        out.spawn_radius_x = 5.5f;
        out.spawn_radius_y = 3.5f;
        out.emit_rate_scale = 0.65f;
        return out;
    }

    // 3. Wall Candle Sconces (0x09FB..0x0A04):
    if (graphic >= 0x09FBu && graphic <= 0x0A04u)
    {
        out.archetype = (uint8_t)HD2D_FIXTURE_CANDLE;
        out.is_compact = 1u;
        hd2d_p_apply_sprite_anchor(&out, sprite_height_px, 44.0f, 0.17f);
        out.offset_x = (graphic <= 0x09FFu) ? -3.0f : 1.0f;
        out.spawn_radius_x = 2.0f;
        out.spawn_radius_y = 1.5f;
        out.emit_rate_scale = 0.70f;
        return out;
    }

    // 4. Wall Torches & Handheld/Standing Torches (0x0A05..0x0A0E, 0x0A12..0x0A14, 0x0F6B):
    if ((graphic >= 0x0A05u && graphic <= 0x0A0Eu) ||
        (graphic >= 0x0A12u && graphic <= 0x0A14u) || graphic == 0x0F6Bu)
    {
        const int is_wall = (graphic >= 0x0A05u && graphic <= 0x0A0Eu);
        out.archetype = (uint8_t)HD2D_FIXTURE_OPEN_FIRE;
        out.is_compact = 1u;
        hd2d_p_apply_sprite_anchor(&out, sprite_height_px, is_wall ? 44.0f : 34.0f, 0.20f);
        if (is_wall)
        {
            out.offset_x = (graphic <= 0x0A09u) ? 2.5f : -4.5f;
        }
        out.spawn_radius_x = 3.5f;
        out.spawn_radius_y = 2.5f;
        out.emit_rate_scale = 0.90f;
        return out;
    }

    // 5. Small Candles & Multi-Arm / Standing Candelabras:
    if ((graphic >= 0x0A0Fu && graphic <= 0x0A11u) || graphic == 0x0A28u ||
        (graphic >= 0x142Cu && graphic <= 0x1437u) ||
        (graphic >= 0x1849u && graphic <= 0x185Au))
    {
        out.archetype = (uint8_t)HD2D_FIXTURE_CANDLE;
        out.is_compact = 1u;
        hd2d_p_apply_sprite_anchor(&out, sprite_height_px, 22.0f, 0.22f);
        out.spawn_radius_x = 1.8f;
        out.spawn_radius_y = 1.2f;
        out.emit_rate_scale = 0.55f;
        return out;
    }
    if (graphic == 0x0A26u || graphic == 0x0A27u || graphic == 0x0A29u ||
        (graphic >= 0x0B1Au && graphic <= 0x0B1Fu) ||
        (graphic >= 0x0B26u && graphic <= 0x0B28u))
    {
        const int is_tall = (graphic >= 0x0B1Au && graphic <= 0x0B28u);
        out.archetype = (uint8_t)HD2D_FIXTURE_CANDLE;
        out.is_compact = 1u;
        hd2d_p_apply_sprite_anchor(&out, sprite_height_px, is_tall ? 58.0f : 42.0f, 0.14f);
        out.offset_x = -0.8f;
        out.spawn_radius_x = 4.5f;
        out.spawn_radius_y = 1.8f;
        out.emit_rate_scale = 0.75f;
        return out;
    }

    // 6. Standing & Pedestal Braziers (0x0E31..0x0E33, 0x19AA..0x19BB, 0x1F2B):
    if ((graphic >= 0x0E31u && graphic <= 0x0E33u) ||
        (graphic >= 0x19AAu && graphic <= 0x19BBu) || graphic == 0x1F2Bu)
    {
        out.archetype = (uint8_t)HD2D_FIXTURE_OPEN_FIRE;
        out.is_compact = 0u;
        if (graphic == 0x19AAu)
        {
            hd2d_p_apply_sprite_anchor(&out, sprite_height_px, 92.0f, 0.12f);
            out.offset_x = 0.8f;
            out.emit_rate_scale = 1.35f;
        }
        else if (graphic >= 0x19ABu && graphic <= 0x19BBu)
        {
            hd2d_p_apply_sprite_anchor(&out, sprite_height_px, 30.0f, 0.30f);
            out.emit_rate_scale = 1.15f;
        }
        else
        {
            hd2d_p_apply_sprite_anchor(&out, sprite_height_px, 49.0f, 0.20f);
            out.offset_x = -0.4f;
            out.emit_rate_scale = 1.25f;
        }
        out.spawn_radius_x = 6.5f;
        out.spawn_radius_y = 3.0f;
        return out;
    }

    // 7. Campfires & Fire Pits (0x0DE1..0x0DEA, 0x0FAC):
    if ((graphic >= 0x0DE1u && graphic <= 0x0DEAu) || graphic == 0x0FACu)
    {
        out.archetype = (uint8_t)HD2D_FIXTURE_OPEN_FIRE;
        out.is_compact = 0u;
        hd2d_p_apply_sprite_anchor(&out, sprite_height_px, 27.0f, 0.36f);
        out.offset_x = 0.6f;
        out.spawn_radius_x = 7.5f;
        out.spawn_radius_y = 3.5f;
        out.emit_rate_scale = 1.35f;
        return out;
    }

    // 8. Stone & Brick Fireplaces (0x0475..0x048E, 0x0935..0x096C):
    if ((graphic >= 0x0475u && graphic <= 0x048Eu) ||
        (graphic >= 0x0935u && graphic <= 0x096Cu))
    {
        out.archetype = (uint8_t)HD2D_FIXTURE_OPEN_FIRE;
        out.is_compact = 0u;
        hd2d_p_apply_sprite_anchor(&out, sprite_height_px, 84.0f, 0.68f);
        out.offset_x = 4.5f;
        out.spawn_radius_x = 6.0f;
        out.spawn_radius_y = 4.0f;
        out.emit_rate_scale = 1.15f;
        return out;
    }

    // 9. Forges & Lava/Fire Tiles:
    if (graphic == 0x0FB1u || (graphic >= 0x197Au && graphic <= 0x19A9u) ||
        (graphic >= 0x12EEu && graphic <= 0x134Du) ||
        (graphic >= 0x343Bu && graphic <= 0x346Cu) ||
        (graphic >= 0x3547u && graphic <= 0x354Cu))
    {
        const int is_forge = (graphic == 0x0FB1u || (graphic >= 0x197Au && graphic <= 0x19A9u));
        out.archetype = (uint8_t)HD2D_FIXTURE_OPEN_FIRE;
        out.is_compact = 0u;
        hd2d_p_apply_sprite_anchor(
            &out, sprite_height_px, is_forge ? 48.0f : 44.0f, is_forge ? 0.35f : 0.45f);
        out.spawn_radius_x = 7.0f;
        out.spawn_radius_y = 3.5f;
        out.emit_rate_scale = 1.20f;
        return out;
    }

    // 10. Moongates & Arcane Portals:
    if (graphic == 0x0F6Cu || graphic == 0x0DDAu || graphic == 0x1FD4u || graphic == 0x1FE7u ||
        (graphic >= 0x373Au && graphic <= 0x3779u))
    {
        out.archetype = (uint8_t)HD2D_FIXTURE_ARCANE_PORTAL;
        out.is_compact = 0u;
        hd2d_p_apply_sprite_anchor(&out, sprite_height_px, 109.0f, 0.40f);
        out.offset_x = -0.8f;
        out.spawn_radius_x = 11.0f;
        out.spawn_radius_y = 22.0f;
        out.emit_rate_scale = 1.50f;
        return out;
    }

    // 11. Magic Fields:
    if (graphic >= 0x398Cu && graphic <= 0x399Fu)
    {
        out.archetype = (uint8_t)HD2D_FIXTURE_OPEN_FIRE;
        out.is_compact = 0u;
        hd2d_p_apply_sprite_anchor(&out, sprite_height_px, 56.0f, 0.45f);
        out.spawn_radius_x = 9.0f;
        out.spawn_radius_y = 10.0f;
        out.emit_rate_scale = 1.15f;
        return out;
    }
    if ((graphic >= 0x3914u && graphic <= 0x3929u) ||
        (graphic >= 0x3946u && graphic <= 0x3964u) ||
        (graphic >= 0x3967u && graphic <= 0x397Au))
    {
        out.archetype = (uint8_t)HD2D_FIXTURE_ARCANE_PORTAL;
        out.is_compact = 0u;
        hd2d_p_apply_sprite_anchor(&out, sprite_height_px, 56.0f, 0.45f);
        out.spawn_radius_x = 9.0f;
        out.spawn_radius_y = 10.0f;
        out.emit_rate_scale = 1.15f;
        return out;
    }

    if (graphic != 0u)
    {
        out.archetype = (uint8_t)HD2D_FIXTURE_CANDLE;
        out.is_compact = 1u;
        hd2d_p_apply_sprite_anchor(&out, sprite_height_px, 44.0f, 0.28f);
        out.spawn_radius_x = 3.0f;
        out.spawn_radius_y = 2.0f;
        out.emit_rate_scale = 0.45f;
    }
    return out;
}

hd2d_particle_ortho_t hd2d_particles_compute_ortho(
    float viewport_x,
    float viewport_y,
    float viewport_width,
    float viewport_height,
    float scene_scale)
{
    const float vw = (viewport_width > 1.0f) ? viewport_width : 1.0f;
    const float vh = (viewport_height > 1.0f) ? viewport_height : 1.0f;
    const float s = (scene_scale > 0.001f) ? scene_scale : 1.0f;

    const float right = viewport_x + vw;
    const float needed_h = viewport_y + vh;

    hd2d_particle_ortho_t o;
    o.right = right * s;
    o.left = viewport_x * s - (o.right - right);
    o.bottom = needed_h * s;
    o.top = viewport_y * s - (o.bottom - needed_h);
    return o;
}

void hd2d_particles_pool_init(hd2d_particle_pool_t *pool)
{
    if (pool == NULL)
    {
        return;
    }
    memset(pool, 0, sizeof(*pool));
    pool->rng_state = 0x13579BDFu;
}

void hd2d_particles_pool_clear(hd2d_particle_pool_t *pool)
{
    if (pool == NULL)
    {
        return;
    }
    pool->count = 0u;
    pool->write_cursor = 0u;
}

void hd2d_particles_pool_clear_transient(hd2d_particle_pool_t *pool)
{
    if (pool == NULL || pool->count == 0u)
    {
        return;
    }
    uint32_t i = 0u;
    while (i < pool->count)
    {
        if ((pool->items[i].flags & HD2D_PARTICLE_FLAG_TRANSIENT) != 0u)
        {
            pool->count--;
            if (i < pool->count)
            {
                pool->items[i] = pool->items[pool->count];
            }
            continue;
        }
        i++;
    }
    if (pool->write_cursor >= pool->count && pool->count < HD2D_PARTICLES_MAX)
    {
        pool->write_cursor = pool->count;
    }
}

void hd2d_particles_pool_shift_world(hd2d_particle_pool_t *pool, float dx, float dy)
{
    if (pool == NULL || pool->count == 0u || (fabsf(dx) < 1e-6f && fabsf(dy) < 1e-6f))
    {
        return;
    }
    const uint32_t count = (pool->count <= HD2D_PARTICLES_MAX) ? pool->count : HD2D_PARTICLES_MAX;
    for (uint32_t i = 0u; i < count; ++i)
    {
        if ((pool->items[i].flags & HD2D_PARTICLE_FLAG_WORLD_PINNED) != 0u)
        {
            pool->items[i].x += dx;
            pool->items[i].y += dy;
        }
    }
}

void hd2d_particles_pool_clear_world_pinned(hd2d_particle_pool_t *pool)
{
    if (pool == NULL || pool->count == 0u)
    {
        return;
    }
    uint32_t i = 0u;
    while (i < pool->count)
    {
        if ((pool->items[i].flags & HD2D_PARTICLE_FLAG_WORLD_PINNED) != 0u)
        {
            pool->count--;
            if (i < pool->count)
            {
                pool->items[i] = pool->items[pool->count];
            }
            continue;
        }
        i++;
    }
    if (pool->write_cursor >= pool->count && pool->count < HD2D_PARTICLES_MAX)
    {
        pool->write_cursor = pool->count;
    }
}

int hd2d_particles_pool_spawn(hd2d_particle_pool_t *pool, const hd2d_particle_t *particle)
{
    if (pool == NULL || particle == NULL)
    {
        return 0;
    }
    uint32_t slot = 0u;
    if (pool->count < HD2D_PARTICLES_MAX)
    {
        slot = pool->count;
        pool->count++;
    }
    else
    {
        slot = pool->write_cursor % HD2D_PARTICLES_MAX;
        pool->write_cursor = (slot + 1u) % HD2D_PARTICLES_MAX;
    }
    pool->items[slot] = *particle;
    return 1;
}

int hd2d_particles_pool_spawn_rain_splash(hd2d_particle_pool_t *pool, float x, float y, float scale)
{
    if (pool == NULL)
    {
        return 0;
    }
    const float s = hd2d_p_clampf(scale, 0.5f, 2.0f);
    hd2d_particle_t splash;
    memset(&splash, 0, sizeof(splash));
    splash.x = x;
    splash.y = y;
    splash.size_x = 7.5f * s;
    splash.size_y = 4.2f * s;
    splash.r = 0.72f;
    splash.g = 0.84f;
    splash.b = 0.98f;
    splash.a = 0.42f;
    splash.age = 0.0f;
    splash.lifetime = 0.28f + 0.14f * hd2d_p_rand01(&pool->rng_state);
    splash.phase = hd2d_p_rand01(&pool->rng_state) * 6.2831853f;
    splash.kind = (uint8_t)HD2D_PARTICLE_RAIN_SPLASH;
    splash.flags = HD2D_PARTICLE_FLAG_NONE;
    return hd2d_particles_pool_spawn(pool, &splash);
}

void hd2d_particles_pool_step(hd2d_particle_pool_t *pool, float dt_seconds)
{
    if (pool == NULL)
    {
        return;
    }

    // Always purge single-frame transient particles from the previous frame first.
    hd2d_particles_pool_clear_transient(pool);

    if (isnan(dt_seconds) || isinf(dt_seconds) || dt_seconds <= 0.0f)
    {
        return;
    }
    const float dt = (dt_seconds > HD2D_PARTICLES_MAX_DT) ? HD2D_PARTICLES_MAX_DT : dt_seconds;

    // Defer splash spawns generated by expiring rain streaks until after the main loop.
    enum { kMaxDeferredSplashes = 64 };
    float splash_x[kMaxDeferredSplashes];
    float splash_y[kMaxDeferredSplashes];
    float splash_scale[kMaxDeferredSplashes];
    uint32_t splash_count = 0u;

    uint32_t i = 0u;
    while (i < pool->count)
    {
        hd2d_particle_t *p = &pool->items[i];
        const float prev_age = p->age;
        p->age += dt;
        if (p->lifetime <= 0.0f || p->age >= p->lifetime)
        {
            if (p->kind == (uint8_t)HD2D_PARTICLE_RAIN_STREAK &&
                (p->flags & HD2D_PARTICLE_FLAG_SPAWN_SPLASH) != 0u &&
                splash_count < kMaxDeferredSplashes)
            {
                splash_x[splash_count] = p->x;
                splash_y[splash_count] = p->y;
                splash_scale[splash_count] = hd2d_p_clampf(p->size_x * 0.7f, 0.65f, 1.5f);
                splash_count++;
            }

            pool->count--;
            if (i < pool->count)
            {
                pool->items[i] = pool->items[pool->count];
            }
            continue;
        }

        if ((p->flags & HD2D_PARTICLE_FLAG_ORBITAL) != 0u)
        {
            // Closed-orbit Lissajous/elliptical midpoint integration around lantern glass crown.
            // Swap-remove invariant figure-8 parity via phase > pi.
            const float rx = p->ax;
            const float ry = p->ay;
            const float omega = p->wobble;
            const float phi = p->phase;
            const float t_mid = prev_age + 0.5f * dt;
            const int is_fig8 = (phi > 3.1415926f);
            const float omega_y = is_fig8 ? (omega * 2.0f) : omega;
            const float phi_y = is_fig8 ? (phi * 2.0f) : (phi + 0.52f);

            p->vx = -rx * omega * sinf(omega * t_mid + phi) +
                    cosf(t_mid * 7.8f + phi * 3.1f) * 2.2f;
            p->vy = ry * omega_y * cosf(omega_y * t_mid + phi_y) +
                    sinf(t_mid * 9.4f + phi * 2.3f) * 1.5f;
            p->x += p->vx * dt;
            p->y += p->vy * dt;
        }
        else
        {
            p->vx += p->ax * dt;
            p->vy += p->ay * dt;
            if (p->drag > 0.0f)
            {
                float damp = 1.0f - p->drag * dt;
                if (damp < 0.0f)
                {
                    damp = 0.0f;
                }
                p->vx *= damp;
                p->vy *= damp;
            }

            float wobble_vx = 0.0f;
            float wobble_vy = 0.0f;
            if (p->wobble != 0.0f)
            {
                const float q1 = p->age * 3.1f + p->phase + p->y * 0.035f;
                const float q2 = p->age * 5.7f - p->phase * 1.3f + p->x * 0.045f;
                wobble_vx = (sinf(q1) * 0.72f + cosf(q2) * 0.28f) * p->wobble;
                wobble_vy = (cosf(q1 * 0.85f) * 0.35f) * p->wobble;
            }
            p->x += (p->vx + wobble_vx) * dt;
            p->y += (p->vy + wobble_vy) * dt;
        }
        i++;
    }

    for (uint32_t s = 0u; s < splash_count; ++s)
    {
        hd2d_particles_pool_spawn_rain_splash(pool, splash_x[s], splash_y[s], splash_scale[s]);
    }
}

static void hd2d_p_emit_quad(
    const hd2d_particle_t *p,
    const hd2d_particle_ortho_t *ortho,
    float inv_span_x,
    float inv_span_y,
    hd2d_particle_vertex_t *out6)
{
    const float life_norm =
        (p->lifetime > 0.0001f) ? hd2d_p_clampf(p->age / p->lifetime, 0.0f, 1.0f) : 0.5f;
    float hx = (p->size_x > 0.25f) ? p->size_x : 0.25f;
    float hy = (p->size_y > 0.25f) ? p->size_y : 0.25f;

    if ((p->flags & HD2D_PARTICLE_FLAG_EXPAND) != 0u)
    {
        const float grow = 1.0f + 1.85f * life_norm;
        hx *= grow;
        hy *= grow;
    }
    if (p->kind == (uint8_t)HD2D_PARTICLE_LANTERN_MOTH)
    {
        // Rapid delicate 30 rad/s geometric wing-flutter modulation across both GL3 & Metal 2D.
        const float flutter = 0.70f + 0.30f * sinf(p->age * 30.0f + p->phase * 7.0f);
        hx *= flutter;
    }

    // Axis vectors in UO screen space (+X right, +Y down).
    float ax_x = hx;
    float ax_y = 0.0f;
    float ay_x = 0.0f;
    float ay_y = hy;

    if ((p->flags & HD2D_PARTICLE_FLAG_ORIENT_VEL) != 0u)
    {
        const float spd2 = p->vx * p->vx + p->vy * p->vy;
        if (spd2 > 1e-4f)
        {
            const float spd = sqrtf(spd2);
            const float inv_spd = 1.0f / spd;
            const float dx = p->vx * inv_spd;
            const float dy = p->vy * inv_spd;
            float stretch_y = hy;
            if (p->kind == (uint8_t)HD2D_PARTICLE_EMBER)
            {
                stretch_y = hd2d_p_clampf(spd * 0.075f, hy * 1.15f, hy * 3.8f);
            }
            // Local +Y aligns with velocity direction; local +X is perpendicular.
            ay_x = dx * stretch_y;
            ay_y = dy * stretch_y;
            ax_x = -dy * hx;
            ax_y = dx * hx;
        }
    }
    else if (p->kind == (uint8_t)HD2D_PARTICLE_HEAT_SMOKE ||
             p->kind == (uint8_t)HD2D_PARTICLE_ARCANE_MOTE)
    {
        const float rot = p->phase + life_norm * 1.1f;
        const float cs = cosf(rot);
        const float sn = sinf(rot);
        ax_x = cs * hx;
        ax_y = sn * hx;
        ay_x = -sn * hy;
        ay_y = cs * hy;
    }

    // 4 corners in screen space: TL(-1,-1), BL(-1,+1), BR(+1,+1), TR(+1,-1)
    const float sx[4] = {
        p->x - ax_x - ay_x,
        p->x - ax_x + ay_x,
        p->x + ax_x + ay_x,
        p->x + ax_x - ay_x
    };
    const float sy[4] = {
        p->y - ax_y - ay_y,
        p->y - ax_y + ay_y,
        p->y + ax_y + ay_y,
        p->y + ax_y - ay_y
    };

    float ndc_x[4];
    float ndc_y[4];
    for (int c = 0; c < 4; ++c)
    {
        ndc_x[c] = (sx[c] - ortho->left) * inv_span_x - 1.0f;
        ndc_y[c] = 1.0f - (sy[c] - ortho->top) * inv_span_y;
    }

    const float kind_f = (float)p->kind;
    const float col[4] = { p->r, p->g, p->b, p->a };
    const float meta[2] = { kind_f, life_norm };

    static const int kTriIdx[6] = { 0, 1, 2, 0, 2, 3 };
    static const float kLocalUV[4][2] = {
        { -1.0f, -1.0f },
        { -1.0f,  1.0f },
        {  1.0f,  1.0f },
        {  1.0f, -1.0f }
    };

    for (int v = 0; v < 6; ++v)
    {
        const int ci = kTriIdx[v];
        out6[v].ndc_pos[0] = ndc_x[ci];
        out6[v].ndc_pos[1] = ndc_y[ci];
        out6[v].local_uv[0] = kLocalUV[ci][0];
        out6[v].local_uv[1] = kLocalUV[ci][1];
        out6[v].color[0] = col[0];
        out6[v].color[1] = col[1];
        out6[v].color[2] = col[2];
        out6[v].color[3] = col[3];
        out6[v].meta[0] = meta[0];
        out6[v].meta[1] = meta[1];
    }
}

static int hd2d_p_is_visible(const hd2d_particle_t *p, const hd2d_particle_ortho_t *ortho)
{
    if (!isfinite(p->x) || !isfinite(p->y) || !isfinite(p->size_x) || !isfinite(p->size_y) ||
        !isfinite(p->a) || p->a <= 0.001f)
    {
        return 0;
    }
    const float r = (p->size_x > p->size_y ? p->size_x : p->size_y) * 1.5f + 2.0f;
    if (p->x + r < ortho->left || p->x - r > ortho->right)
    {
        return 0;
    }
    if (p->y + r < ortho->top || p->y - r > ortho->bottom)
    {
        return 0;
    }
    return 1;
}

size_t hd2d_particles_build_vertices(
    const hd2d_particle_pool_t *pool,
    const hd2d_particle_ortho_t *ortho,
    hd2d_particle_vertex_t *out_vertices,
    size_t max_vertices,
    hd2d_particle_batch_counts_t *out_counts)
{
    if (out_counts != NULL)
    {
        memset(out_counts, 0, sizeof(*out_counts));
    }
    if (pool == NULL || ortho == NULL || out_vertices == NULL ||
        pool->count == 0u || max_vertices < 6u)
    {
        return 0u;
    }

    const float span_x = ortho->right - ortho->left;
    const float span_y = ortho->bottom - ortho->top;
    if (span_x <= 0.001f || span_y <= 0.001f)
    {
        return 0u;
    }
    const float inv_span_x = 2.0f / span_x;
    const float inv_span_y = 2.0f / span_y;

    const uint32_t count = (pool->count <= HD2D_PARTICLES_MAX) ? pool->count : HD2D_PARTICLES_MAX;
    size_t v_out = 0u;
    uint32_t alpha_particles = 0u;
    uint32_t add_particles = 0u;

    // Pass 1: Alpha-blended particles (RainStreak, RainSplash, Snow, DustMote).
    for (uint32_t i = 0u; i < count; ++i)
    {
        if (v_out + 6u > max_vertices)
        {
            break;
        }
        const hd2d_particle_t *p = &pool->items[i];
        if (hd2d_particle_kind_is_additive(p->kind))
        {
            continue;
        }
        if (!hd2d_p_is_visible(p, ortho))
        {
            continue;
        }
        hd2d_p_emit_quad(p, ortho, inv_span_x, inv_span_y, &out_vertices[v_out]);
        v_out += 6u;
        alpha_particles++;
    }
    const uint32_t alpha_verts = (uint32_t)v_out;

    // Pass 2: Additive HDR particles (Ember, SpellSpark).
    for (uint32_t i = 0u; i < count; ++i)
    {
        if (v_out + 6u > max_vertices)
        {
            break;
        }
        const hd2d_particle_t *p = &pool->items[i];
        if (!hd2d_particle_kind_is_additive(p->kind))
        {
            continue;
        }
        if (!hd2d_p_is_visible(p, ortho))
        {
            continue;
        }
        hd2d_p_emit_quad(p, ortho, inv_span_x, inv_span_y, &out_vertices[v_out]);
        v_out += 6u;
        add_particles++;
    }
    const uint32_t add_verts = (uint32_t)(v_out - (size_t)alpha_verts);

    if (out_counts != NULL)
    {
        out_counts->alpha_vertices = alpha_verts;
        out_counts->additive_vertices = add_verts;
        out_counts->alpha_particles = alpha_particles;
        out_counts->additive_particles = add_particles;
    }

    return v_out;
}

hd2d_particle_pool_t *hd2d_particles_global_pool(void)
{
    if (!s_global_pool_inited)
    {
        hd2d_particles_pool_init(&s_global_pool);
        s_global_pool_inited = 1;
    }
    return &s_global_pool;
}

#if defined(USE_GL3) || defined(USE_GLES)

#ifndef GL_VERTEX_ARRAY_BINDING
#define GL_VERTEX_ARRAY_BINDING 0x85B5
#endif
#ifndef GL_BLEND_SRC_RGB
#define GL_BLEND_SRC_RGB 0x80C9
#endif
#ifndef GL_BLEND_DST_RGB
#define GL_BLEND_DST_RGB 0x80C8
#endif
#ifndef GL_BLEND_SRC_ALPHA
#define GL_BLEND_SRC_ALPHA 0x80CB
#endif
#ifndef GL_BLEND_DST_ALPHA
#define GL_BLEND_DST_ALPHA 0x80CA
#endif
#ifndef GL_BLEND_EQUATION_RGB
#define GL_BLEND_EQUATION_RGB 0x8009
#endif
#ifndef GL_BLEND_EQUATION_ALPHA
#define GL_BLEND_EQUATION_ALPHA 0x883D
#endif

typedef void (*hd2d_p_glBlendFuncSeparate_fn)(GLenum, GLenum, GLenum, GLenum);
typedef void (*hd2d_p_glBlendEquationSeparate_fn)(GLenum, GLenum);

static hd2d_p_glBlendFuncSeparate_fn s_blend_func_sep = NULL;
static hd2d_p_glBlendEquationSeparate_fn s_blend_eq_sep = NULL;
static int s_blend_procs_resolved = 0;

static void hd2d_p_resolve_blend_procs(void)
{
    if (s_blend_procs_resolved)
    {
        return;
    }
    void *p_func = (void *)SDL_GL_GetProcAddress("glBlendFuncSeparate");
    void *p_eq = (void *)SDL_GL_GetProcAddress("glBlendEquationSeparate");
    if (p_func != NULL)
    {
        memcpy(&s_blend_func_sep, &p_func, sizeof(s_blend_func_sep));
    }
    if (p_eq != NULL)
    {
        memcpy(&s_blend_eq_sep, &p_eq, sizeof(s_blend_eq_sep));
    }
    s_blend_procs_resolved = 1;
}

static hd2d_particle_vertex_t s_vertex_scratch[HD2D_PARTICLES_MAX_VERTICES];

static const char *kParticleVertBody =
    "layout (location = 0) in vec2 inNdcPos;\n"
    "layout (location = 1) in vec2 inLocalUV;\n"
    "layout (location = 2) in vec4 inColor;\n"
    "layout (location = 3) in vec2 inMeta;\n"
    "out vec2 vLocal;\n"
    "out vec4 vColor;\n"
    "out vec2 vMeta;\n"
    "void main()\n"
    "{\n"
    "    vLocal = inLocalUV;\n"
    "    vColor = inColor;\n"
    "    vMeta = inMeta;\n"
    "    gl_Position = vec4(inNdcPos, 0.0, 1.0);\n"
    "}\n";

static const char *kParticleFragPrecisionHeader =
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
    "precision highp float;\n"
    "#else\n"
    "precision mediump float;\n"
    "#endif\n";

static const char *kParticleFragBody =
    "in vec2 vLocal;\n"
    "in vec4 vColor;\n"
    "in vec2 vMeta;\n"
    "out highp vec4 xuo_fragColor;\n"
    "vec3 sanitizeHDR(vec3 c)\n"
    "{\n"
    "    c = vec3(\n"
    "        (isnan(c.r) || isinf(c.r)) ? 0.0 : c.r,\n"
    "        (isnan(c.g) || isinf(c.g)) ? 0.0 : c.g,\n"
    "        (isnan(c.b) || isinf(c.b)) ? 0.0 : c.b);\n"
    "    return clamp(max(c, vec3(0.0)), vec3(0.0), vec3(65504.0));\n"
    "}\n"
    "float sanitizeAlpha(float a)\n"
    "{\n"
    "    float clean = (isnan(a) || isinf(a)) ? 0.0 : a;\n"
    "    return clamp(clean, 0.0, 1.0);\n"
    "}\n"
    "void main()\n"
    "{\n"
    "    float kind = vMeta.x;\n"
    "    float age = clamp(vMeta.y, 0.0, 1.0);\n"
    "    float alpha = 0.0;\n"
    "    vec3 rgb = sanitizeHDR(vColor.rgb);\n"
    "    float baseA = sanitizeAlpha(vColor.a);\n"
    "    if (kind < 0.5)\n"
    "    {\n"
    "        // 0: RainStreak - angled motion-blurred drop streak\n"
    "        float coreX = smoothstep(1.0, 0.0, abs(vLocal.x));\n"
    "        float headY = smoothstep(1.0, 0.45, vLocal.y);\n"
    "        float tailY = smoothstep(-1.0, 0.35, vLocal.y);\n"
    "        alpha = coreX * coreX * headY * tailY * baseA;\n"
    "    }\n"
    "    else if (kind < 1.5)\n"
    "    {\n"
    "        // 1: RainSplash - expanding ground ripple ring\n"
    "        float r = length(vLocal);\n"
    "        float ringRadius = 0.18 + age * 0.72;\n"
    "        float ringDist = (r - ringRadius) / 0.14;\n"
    "        float ringBand = exp(-(ringDist * ringDist));\n"
    "        float fade = (1.0 - age) * smoothstep(0.0, 0.15, age);\n"
    "        alpha = ringBand * fade * baseA;\n"
    "    }\n"
    "    else if (kind < 2.5)\n"
    "    {\n"
    "        // 2: Snow - soft radial flake\n"
    "        float r = length(vLocal);\n"
    "        if (r >= 1.0) discard;\n"
    "        float soft = smoothstep(1.0, 0.12, r);\n"
    "        float core = smoothstep(0.45, 0.0, r) * 0.35;\n"
    "        alpha = clamp(soft * soft + core, 0.0, 1.0) * baseA;\n"
    "    }\n"
    "    else if (kind < 3.5)\n"
    "    {\n"
    "        // 3: DustMote - soft floating dungeon ash/mist wisp\n"
    "        float r = length(vLocal);\n"
    "        if (r >= 1.0) discard;\n"
    "        float wisp = exp(-r * r * 3.4) * smoothstep(1.0, 0.2, r);\n"
    "        float env = smoothstep(0.0, 0.22, age) * smoothstep(1.0, 0.72, age);\n"
    "        alpha = wisp * env * baseA;\n"
    "    }\n"
    "    else if (kind < 4.5)\n"
    "    {\n"
    "        // 4: Ember - velocity-stretched incandescent spark w/ blackbody cooling ramp\n"
    "        float tailProg = clamp((vLocal.y + 1.0) * 0.5, 0.0, 1.0);\n"
    "        float taper = mix(0.28, 1.0, tailProg);\n"
    "        float dx = vLocal.x / taper;\n"
    "        float dy = (vLocal.y - 0.18) * ((vLocal.y > 0.18) ? 1.30 : 0.85);\n"
    "        float r2 = dx * dx + dy * dy;\n"
    "        if (r2 >= 1.0) discard;\n"
    "        float core = exp(-r2 * 14.0);\n"
    "        float trail = exp(-r2 * 4.0) * smoothstep(1.0, 0.08, sqrt(r2));\n"
    "        float coolT = clamp(age * 0.92 + (1.0 - tailProg) * 0.24, 0.0, 1.0);\n"
    "        vec3 cHot = vec3(1.00, 0.96, 0.82);\n"
    "        vec3 cAmber = vec3(1.00, 0.50, 0.10);\n"
    "        vec3 cCrimson = vec3(0.76, 0.10, 0.02);\n"
    "        vec3 bb = (coolT < 0.36) ? mix(cHot, cAmber, coolT / 0.36)\n"
    "                                 : mix(cAmber, cCrimson, (coolT - 0.36) / 0.64);\n"
    "        float env = smoothstep(0.0, 0.07, age) * pow(max(1.0 - age, 0.0), 1.30);\n"
    "        float energy = (trail * 0.68 + core * 0.96) * env * baseA;\n"
    "        float gain = max(max(rgb.r, max(rgb.g, rgb.b)), 1.0);\n"
    "        vec3 linHDR = sanitizeHDR(mix(bb * gain, cHot * (gain * 1.4), core * (1.0 - 0.55 * age)) * energy);\n"
    "        vec3 encoded = pow(min(linHDR, vec3(3.2)), vec3(1.0 / 2.2));\n"
    "        xuo_fragColor = vec4(sanitizeHDR(encoded), 1.0);\n"
    "        return;\n"
    "    }\n"
    "    else if (kind < 5.5)\n"
    "    {\n"
    "        // 5: SpellSpark - high-intensity HDR impact/trail burst (additive, sRGB-encoded)\n"
    "        float r = length(vec2(vLocal.x * 1.15, vLocal.y));\n"
    "        if (r >= 1.0) discard;\n"
    "        float core = exp(-r * r * 5.2) * smoothstep(1.0, 0.1, r);\n"
    "        float glint = smoothstep(0.32, 0.0, r);\n"
    "        float env = (1.0 - age) * (1.0 - 0.35 * age);\n"
    "        float energy = (core * 0.65 + glint * 0.80) * env * baseA;\n"
    "        vec3 linHDR = sanitizeHDR(rgb * energy + vec3(glint * 0.25 * env * baseA));\n"
    "        vec3 encoded = pow(min(linHDR, vec3(3.2)), vec3(1.0 / 2.2));\n"
    "        xuo_fragColor = vec4(sanitizeHDR(encoded), 1.0);\n"
    "        return;\n"
    "    }\n"
    "    else if (kind < 6.5)\n"
    "    {\n"
    "        // 6: HeatSmoke - silky curling warm smoke/heat wisp (alpha batch)\n"
    "        float r = length(vLocal);\n"
    "        if (r >= 1.0) discard;\n"
    "        float lobe1 = sin(vLocal.x * 3.1 + vLocal.y * 2.3) * cos(vLocal.y * 2.6 - vLocal.x * 1.9 + age * 2.2);\n"
    "        float lobe2 = sin(vLocal.x * 5.0 - vLocal.y * 4.2);\n"
    "        float wisp = clamp(0.62 + 0.25 * lobe1 + 0.13 * lobe2, 0.15, 1.0);\n"
    "        float radial = pow(max(0.0, 1.0 - r * r), 2.15);\n"
    "        float env = smoothstep(0.0, 0.24, age) * smoothstep(1.0, 0.50, age);\n"
    "        alpha = radial * wisp * env * baseA;\n"
    "    }\n"
    "    else if (kind < 7.5)\n"
    "    {\n"
    "        // 7: LanternMoth - crisp nocturnal lantern moth w/ fluttering dual wing silhouette\n"
    "        float r2 = dot(vLocal, vLocal);\n"
    "        if (r2 >= 1.15) discard;\n"
    "        float env = smoothstep(0.0, 0.16, age) * smoothstep(1.0, 0.78, age);\n"
    "        float body = smoothstep(1.0, 0.15, length(vec2(vLocal.x * 4.4, vLocal.y * 1.95)));\n"
    "        vec2 wp = vec2((abs(vLocal.x) - 0.34) / 0.46, (vLocal.y + 0.06) * 1.55);\n"
    "        float wings = smoothstep(1.0, 0.18, length(wp)) * 0.88;\n"
    "        float glint = exp(-r2 * 8.5) * 0.26;\n"
    "        float shape = clamp(max(body, wings) + glint, 0.0, 1.0);\n"
    "        vec3 mothCol = mix(rgb, vec3(1.18, 1.04, 0.80) * 1.35, body * 0.60);\n"
    "        vec3 linHDR = sanitizeHDR(mothCol * shape * env * baseA);\n"
    "        vec3 encoded = pow(min(linHDR, vec3(2.8)), vec3(1.0 / 2.2));\n"
    "        xuo_fragColor = vec4(sanitizeHDR(encoded), 1.0);\n"
    "        return;\n"
    "    }\n"
    "    else if (kind < 8.5)\n"
    "    {\n"
    "        // 8: CandleShimmer - serene tiny warm micro-mote right at candle wick\n"
    "        float r2 = dot(vLocal, vLocal);\n"
    "        if (r2 >= 1.0) discard;\n"
    "        float core = exp(-r2 * 11.0);\n"
    "        float halo = exp(-r2 * 4.5) * smoothstep(1.0, 0.15, sqrt(r2)) * 0.42;\n"
    "        float env = smoothstep(0.0, 0.20, age) * smoothstep(1.0, 0.65, age);\n"
    "        vec3 linHDR = sanitizeHDR(rgb * (core * 0.85 + halo) * env * baseA);\n"
    "        vec3 encoded = pow(min(linHDR, vec3(2.4)), vec3(1.0 / 2.2));\n"
    "        xuo_fragColor = vec4(sanitizeHDR(encoded), 1.0);\n"
    "        return;\n"
    "    }\n"
    "    else\n"
    "    {\n"
    "        // 9: ArcaneMote - crisp 4-point diamond/star spectral moongate/field mote\n"
    "        float r2 = dot(vLocal, vLocal);\n"
    "        if (r2 >= 1.0) discard;\n"
    "        float starD = pow(abs(vLocal.x), 0.72) + pow(abs(vLocal.y), 0.72);\n"
    "        float star = exp(-starD * 3.8);\n"
    "        float core = exp(-r2 * 14.0);\n"
    "        float halo = exp(-r2 * 4.5) * smoothstep(1.0, 0.15, sqrt(r2)) * 0.35;\n"
    "        float env = smoothstep(0.0, 0.14, age) * (1.0 - age * age);\n"
    "        float energy = clamp(star * 0.78 + core * 0.85 + halo, 0.0, 1.0) * env * baseA;\n"
    "        vec3 linHDR = sanitizeHDR(mix(rgb, rgb * 1.45 + vec3(0.30), core * 0.65) * energy);\n"
    "        vec3 encoded = pow(min(linHDR, vec3(3.2)), vec3(1.0 / 2.2));\n"
    "        xuo_fragColor = vec4(sanitizeHDR(encoded), 1.0);\n"
    "        return;\n"
    "    }\n"
    "    if (alpha <= 0.002)\n"
    "    {\n"
    "        discard;\n"
    "    }\n"
    "    xuo_fragColor = vec4(sanitizeHDR(rgb), sanitizeAlpha(alpha));\n"
    "}\n";

static GLuint hd2d_p_compile_shader(GLenum type, const char *label, const char *src)
{
    GLuint shader = glCreateShader(type);
    if (shader == 0u)
    {
        return 0u;
    }
    glShaderSource(shader, 1, &src, NULL);
    glCompileShader(shader);

    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok != GL_TRUE)
    {
        char log_buf[1024];
        memset(log_buf, 0, sizeof(log_buf));
        glGetShaderInfoLog(shader, (GLsizei)(sizeof(log_buf) - 1), NULL, log_buf);
        fprintf(stderr, "hd2d_particles: %s compile failed: %s\n", label, log_buf);
        glDeleteShader(shader);
        return 0u;
    }
    return shader;
}

static GLuint hd2d_p_build_program(void)
{
    const char *ver_line = glctx_shader_version_string();
    if (ver_line == NULL || ver_line[0] == '\0')
    {
        return 0u;
    }

    char vs_src[1024];
    char fs_src[12288];
    int vs_len = snprintf(vs_src, sizeof(vs_src), "%s\n%s", ver_line, kParticleVertBody);
    int fs_len = snprintf(
        fs_src, sizeof(fs_src), "%s\n%s%s", ver_line, kParticleFragPrecisionHeader, kParticleFragBody);
    if (vs_len <= 0 || (size_t)vs_len >= sizeof(vs_src) ||
        fs_len <= 0 || (size_t)fs_len >= sizeof(fs_src))
    {
        fprintf(stderr, "hd2d_particles: shader source buffer overflow\n");
        return 0u;
    }

    GLuint vs = hd2d_p_compile_shader(GL_VERTEX_SHADER, "particle_vs", vs_src);
    if (vs == 0u)
    {
        return 0u;
    }
    GLuint fs = hd2d_p_compile_shader(GL_FRAGMENT_SHADER, "particle_fs", fs_src);
    if (fs == 0u)
    {
        glDeleteShader(vs);
        return 0u;
    }

    GLuint prog = glCreateProgram();
    if (prog == 0u)
    {
        glDeleteShader(vs);
        glDeleteShader(fs);
        return 0u;
    }

    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint ok = GL_FALSE;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (ok != GL_TRUE)
    {
        char log_buf[1024];
        memset(log_buf, 0, sizeof(log_buf));
        glGetProgramInfoLog(prog, (GLsizei)(sizeof(log_buf) - 1), NULL, log_buf);
        fprintf(stderr, "hd2d_particles: program link failed: %s\n", log_buf);
        glDeleteProgram(prog);
        return 0u;
    }
    return prog;
}

static void hd2d_p_setup_attribs(void)
{
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(
        0,
        2,
        GL_FLOAT,
        GL_FALSE,
        (GLsizei)sizeof(hd2d_particle_vertex_t),
        (const void *)offsetof(hd2d_particle_vertex_t, ndc_pos));

    glEnableVertexAttribArray(1);
    glVertexAttribPointer(
        1,
        2,
        GL_FLOAT,
        GL_FALSE,
        (GLsizei)sizeof(hd2d_particle_vertex_t),
        (const void *)offsetof(hd2d_particle_vertex_t, local_uv));

    glEnableVertexAttribArray(2);
    glVertexAttribPointer(
        2,
        4,
        GL_FLOAT,
        GL_FALSE,
        (GLsizei)sizeof(hd2d_particle_vertex_t),
        (const void *)offsetof(hd2d_particle_vertex_t, color));

    glEnableVertexAttribArray(3);
    glVertexAttribPointer(
        3,
        2,
        GL_FLOAT,
        GL_FALSE,
        (GLsizei)sizeof(hd2d_particle_vertex_t),
        (const void *)offsetof(hd2d_particle_vertex_t, meta));
}

int hd2d_particles_gpu_init(hd2d_particles_gpu_t *gpu)
{
    if (gpu == NULL)
    {
        return 0;
    }
    if (gpu->initialized)
    {
        return 1;
    }
    if (gpu->failed)
    {
        return 0;
    }
    if (SDL_GL_GetCurrentContext() == NULL)
    {
        return 0;
    }

    GLuint prog = hd2d_p_build_program();
    if (prog == 0u)
    {
        gpu->failed = 1;
        return 0;
    }

    GLint saved_vao = 0;
    GLint saved_vbo = 0;
    const int has_vao = glctx_caps_get()->has_vao ? 1 : 0;
    if (has_vao)
    {
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &saved_vao);
    }
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &saved_vbo);

    GLuint vao = 0u;
    if (has_vao)
    {
        glGenVertexArrays(1, &vao);
        glBindVertexArray(vao);
    }

    GLuint vbo = 0u;
    const size_t cap_bytes = sizeof(hd2d_particle_vertex_t) * HD2D_PARTICLES_MAX_VERTICES;
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)cap_bytes, NULL, GL_DYNAMIC_DRAW);

    if (has_vao && vao != 0u)
    {
        hd2d_p_setup_attribs();
        glBindVertexArray((GLuint)saved_vao);
    }
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)saved_vbo);

    hd2d_p_resolve_blend_procs();

    gpu->program = (uint32_t)prog;
    gpu->vao = (uint32_t)vao;
    gpu->vbo = (uint32_t)vbo;
    gpu->vbo_capacity_bytes = cap_bytes;
    gpu->initialized = 1;
    return 1;
}

int hd2d_particles_gpu_render(
    hd2d_particles_gpu_t *gpu,
    const hd2d_particle_pool_t *pool,
    const hd2d_particle_render_pass_t *pass,
    hd2d_particle_render_result_t *out_result)
{
    if (out_result != NULL)
    {
        memset(out_result, 0, sizeof(*out_result));
    }
    if (gpu == NULL || pool == NULL || pass == NULL)
    {
        return 0;
    }
    if (!gpu->initialized && !hd2d_particles_gpu_init(gpu))
    {
        return 0;
    }
    if (pool->count == 0u || pass->target_width <= 0 || pass->target_height <= 0)
    {
        return 1;
    }

    const hd2d_particle_ortho_t ortho = hd2d_particles_compute_ortho(
        pass->viewport_x,
        pass->viewport_y,
        pass->viewport_width,
        pass->viewport_height,
        pass->scene_scale);

    hd2d_particle_batch_counts_t counts;
    const size_t total_verts = hd2d_particles_build_vertices(
        pool, &ortho, s_vertex_scratch, HD2D_PARTICLES_MAX_VERTICES, &counts);
    if (total_verts == 0u)
    {
        return 1;
    }

    // Save full caller GL state cleanly.
    GLint saved_fbo = 0;
    GLint saved_vp[4] = { 0, 0, 0, 0 };
    GLint saved_prog = 0;
    GLint saved_vao = 0;
    GLint saved_vbo = 0;
    GLint saved_blend_src_rgb = GL_ONE;
    GLint saved_blend_dst_rgb = GL_ZERO;
    GLint saved_blend_src_alpha = GL_ONE;
    GLint saved_blend_dst_alpha = GL_ZERO;
    GLint saved_blend_eq_rgb = GL_FUNC_ADD;
    GLint saved_blend_eq_alpha = GL_FUNC_ADD;
    GLboolean saved_color_mask[4] = { GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
    GLboolean saved_depth_mask = GL_TRUE;
    const GLboolean saved_depth = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean saved_stencil = glIsEnabled(GL_STENCIL_TEST);
    const GLboolean saved_blend = glIsEnabled(GL_BLEND);
    const GLboolean saved_scissor = glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean saved_cull = glIsEnabled(GL_CULL_FACE);

    const int has_vao = glctx_caps_get()->has_vao ? 1 : 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &saved_fbo);
    glGetIntegerv(GL_VIEWPORT, saved_vp);
    glGetIntegerv(GL_CURRENT_PROGRAM, &saved_prog);
    if (has_vao)
    {
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &saved_vao);
    }
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &saved_vbo);
    glGetIntegerv(GL_BLEND_SRC_RGB, &saved_blend_src_rgb);
    glGetIntegerv(GL_BLEND_DST_RGB, &saved_blend_dst_rgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &saved_blend_src_alpha);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &saved_blend_dst_alpha);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &saved_blend_eq_rgb);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &saved_blend_eq_alpha);
    glGetBooleanv(GL_COLOR_WRITEMASK, saved_color_mask);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &saved_depth_mask);

    if (!pass->target_use_current)
    {
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)pass->target_fbo);
    }
    glViewport(0, 0, pass->target_width, pass->target_height);

    // Particles render in front of world sprites inside HDR Scene FBO with depth test & writes off.
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);

    glUseProgram((GLuint)gpu->program);
    if (has_vao && gpu->vao != 0u)
    {
        glBindVertexArray((GLuint)gpu->vao);
    }
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)gpu->vbo);
    if (!has_vao)
    {
        hd2d_p_setup_attribs();
    }

    // Single dynamic VBO upload (orphan then sub-upload active vertex slice).
    const size_t upload_bytes = total_verts * sizeof(hd2d_particle_vertex_t);
    glBufferData(
        GL_ARRAY_BUFFER,
        (GLsizeiptr)gpu->vbo_capacity_bytes,
        NULL,
        GL_DYNAMIC_DRAW);
    glBufferSubData(
        GL_ARRAY_BUFFER,
        0,
        (GLsizeiptr)upload_bytes,
        s_vertex_scratch);

    int draws = 0;

    // Draw Call 1 (optional): Alpha-blended weather & ambient dust/mist motes.
    if (counts.alpha_vertices > 0u)
    {
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glDrawArrays(GL_TRIANGLES, 0, (GLsizei)counts.alpha_vertices);
        draws++;
    }

    // Draw Call 2 (optional): Additive HDR embers & spell-impact sparks.
    if (counts.additive_vertices > 0u)
    {
        glBlendFunc(GL_ONE, GL_ONE);
        glDrawArrays(
            GL_TRIANGLES,
            (GLint)counts.alpha_vertices,
            (GLsizei)counts.additive_vertices);
        draws++;
    }

    // Restore full caller GL state.
    if (!pass->target_use_current)
    {
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)saved_fbo);
    }
    glViewport(saved_vp[0], saved_vp[1], saved_vp[2], saved_vp[3]);
    glUseProgram((GLuint)saved_prog);
    if (has_vao)
    {
        glBindVertexArray((GLuint)saved_vao);
    }
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)saved_vbo);

    if (s_blend_func_sep != NULL)
    {
        s_blend_func_sep(
            (GLenum)saved_blend_src_rgb,
            (GLenum)saved_blend_dst_rgb,
            (GLenum)saved_blend_src_alpha,
            (GLenum)saved_blend_dst_alpha);
    }
    else
    {
        glBlendFunc((GLenum)saved_blend_src_rgb, (GLenum)saved_blend_dst_rgb);
    }

    if (s_blend_eq_sep != NULL)
    {
        s_blend_eq_sep((GLenum)saved_blend_eq_rgb, (GLenum)saved_blend_eq_alpha);
    }
    else
    {
        glBlendEquation((GLenum)saved_blend_eq_rgb);
    }

    glColorMask(
        saved_color_mask[0], saved_color_mask[1], saved_color_mask[2], saved_color_mask[3]);
    glDepthMask(saved_depth_mask);
    if (saved_blend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    if (saved_depth) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (saved_stencil) glEnable(GL_STENCIL_TEST); else glDisable(GL_STENCIL_TEST);
    if (saved_scissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    if (saved_cull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);

    if (out_result != NULL)
    {
        out_result->draw_calls = draws;
        out_result->rendered_particles = (int)(counts.alpha_particles + counts.additive_particles);
        out_result->alpha_particles = (int)counts.alpha_particles;
        out_result->additive_particles = (int)counts.additive_particles;
        out_result->uploaded_bytes = upload_bytes;
    }
    return 1;
}

void hd2d_particles_gpu_destroy(hd2d_particles_gpu_t *gpu)
{
    if (gpu == NULL)
    {
        return;
    }

    if (SDL_GL_GetCurrentContext() != NULL)
    {
        if (gpu->program != 0u)
        {
            glDeleteProgram((GLuint)gpu->program);
        }
        if (gpu->vbo != 0u)
        {
            GLuint vbo = (GLuint)gpu->vbo;
            glDeleteBuffers(1, &vbo);
        }
        if (glctx_caps_get()->has_vao && gpu->vao != 0u)
        {
            GLuint vao = (GLuint)gpu->vao;
            glDeleteVertexArrays(1, &vao);
        }
    }

    memset(gpu, 0, sizeof(*gpu));
}

#else // !(defined(USE_GL3) || defined(USE_GLES))

int hd2d_particles_gpu_init(hd2d_particles_gpu_t *gpu)
{
    (void)gpu;
    return 0;
}

int hd2d_particles_gpu_render(
    hd2d_particles_gpu_t *gpu,
    const hd2d_particle_pool_t *pool,
    const hd2d_particle_render_pass_t *pass,
    hd2d_particle_render_result_t *out_result)
{
    (void)gpu;
    (void)pool;
    (void)pass;
    if (out_result != NULL)
    {
        memset(out_result, 0, sizeof(*out_result));
    }
    return 0;
}

void hd2d_particles_gpu_destroy(hd2d_particles_gpu_t *gpu)
{
    if (gpu != NULL)
    {
        memset(gpu, 0, sizeof(*gpu));
    }
}

#endif // defined(USE_GL3) || defined(USE_GLES)
