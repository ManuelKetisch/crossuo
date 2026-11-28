// SPDX-License-Identifier: AGPL-3.0-or-later

#ifndef EXTERNAL_GFX_HD2D_PARTICLES_H
#define EXTERNAL_GFX_HD2D_PARTICLES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Maximum fixed-capacity particle pool size (zero dynamic heap allocations during gameplay).
#define HD2D_PARTICLES_MAX 2048u
#define HD2D_PARTICLES_MAX_VERTICES (HD2D_PARTICLES_MAX * 6u)

// Clamped simulation step ceiling (prevents particle explosion after alt-tab/pause).
#define HD2D_PARTICLES_MAX_DT 0.1f

// Procedural particle shapes & blend partition:
//   Alpha-blended batch (GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA): 0..3, 6
//   Additive HDR batch  (GL_ONE, GL_ONE; peak RGB > 1.15 for MOD-009 bloom): 4..5, 7..9
typedef enum hd2d_particle_kind_t
{
    HD2D_PARTICLE_RAIN_STREAK = 0,
    HD2D_PARTICLE_RAIN_SPLASH = 1,
    HD2D_PARTICLE_SNOW = 2,
    HD2D_PARTICLE_DUST_MOTE = 3,
    HD2D_PARTICLE_EMBER = 4,
    HD2D_PARTICLE_SPELL_SPARK = 5,
    HD2D_PARTICLE_HEAT_SMOKE = 6,
    HD2D_PARTICLE_LANTERN_MOTH = 7,
    HD2D_PARTICLE_CANDLE_SHIMMER = 8,
    HD2D_PARTICLE_ARCANE_MOTE = 9
} hd2d_particle_kind_t;

// Particle behavior flags.
#define HD2D_PARTICLE_FLAG_NONE 0x00u
// Single-frame particle submitted by CWeather; automatically purged after step/frame.
#define HD2D_PARTICLE_FLAG_TRANSIENT 0x01u
// Rain streak spawns an expanding ground ripple splash when its lifetime expires.
#define HD2D_PARTICLE_FLAG_SPAWN_SPLASH 0x02u
// Orient quad along velocity vector (used by rain streaks, fire embers, moths & spell sparks).
#define HD2D_PARTICLE_FLAG_ORIENT_VEL 0x04u
// World-space locked particle shifted smoothly by camera delta each frame.
#define HD2D_PARTICLE_FLAG_WORLD_PINNED 0x08u
// Closed-orbit Lissajous/elliptical lantern moth path (ax=rx, ay=ry, wobble=signedOmega, phase=phi).
#define HD2D_PARTICLE_FLAG_ORBITAL 0x10u
// Smoothly expand quad radius over lifetime (rising heat wisps / soft smoke curls).
#define HD2D_PARTICLE_FLAG_EXPAND 0x20u

// World light fixture visual archetype & pixel-exact sprite anchor offset.
typedef enum hd2d_fixture_archetype_t
{
    HD2D_FIXTURE_NONE = 0,
    HD2D_FIXTURE_ENCLOSED_LANTERN = 1,
    HD2D_FIXTURE_OPEN_FIRE = 2,
    HD2D_FIXTURE_CANDLE = 3,
    HD2D_FIXTURE_ARCANE_PORTAL = 4
} hd2d_fixture_archetype_t;

typedef struct hd2d_fixture_anchor_t
{
    uint8_t archetype;             // hd2d_fixture_archetype_t
    uint8_t is_compact;            // 1 for small hanging lanterns / candles / handheld torches
    uint8_t _pad[2];
    float offset_x;                // Logical 1x UO px offset from DrawX
    float offset_y;                // Logical 1x UO px offset from DrawY (negative = UP)
    float elevation_above_base_px; // True vertical height above sprite base (logical px)
    float spawn_radius_x;          // Horizontal emission radius (logical px)
    float spawn_radius_y;          // Vertical emission radius (logical px)
    float emit_rate_scale;         // Relative emission rate multiplier
} hd2d_fixture_anchor_t;

// Single simulated or transient particle in UO logical screen coordinates.
typedef struct hd2d_particle_t
{
    float x;
    float y;
    float vx;
    float vy;
    float ax;
    float ay;
    float size_x;    // Half-width (or streak half-thickness when ORIENT_VEL)
    float size_y;    // Half-height (or streak half-length when ORIENT_VEL)
    float r;         // Linear/HDR red (> 1.15 for additive bloom sparks/embers)
    float g;         // Linear/HDR green
    float b;         // Linear/HDR blue
    float a;         // Base opacity [0, 1]
    float age;       // Elapsed seconds
    float lifetime;  // Total lifetime in seconds (> 0 for persistent particles)
    float phase;     // Deterministic wobble/shimmer phase
    float wobble;    // Horizontal sine drift amplitude (px/s)
    float drag;      // Velocity damping factor (1/s)
    uint8_t kind;    // hd2d_particle_kind_t
    uint8_t flags;   // HD2D_PARTICLE_FLAG_*
    uint8_t _pad[2];
} hd2d_particle_t;

// Packed dynamic VBO vertex layout (40 bytes, GL 3.3 core + GLES 3.0 compatible).
typedef struct hd2d_particle_vertex_t
{
    float ndc_pos[2];  // location 0: clip/NDC position
    float local_uv[2]; // location 1: quad local coordinates in [-1, +1]
    float color[4];    // location 2: HDR rgb + opacity
    float meta[2];     // location 3: x = kind (0..5), y = normalized age [0, 1]
} hd2d_particle_vertex_t;

// Exact world-space orthographic bounds matching HD2DPassHost ApplyWorldViewParamsCallback().
typedef struct hd2d_particle_ortho_t
{
    float left;
    float right;
    float bottom;
    float top;
} hd2d_particle_ortho_t;

// Fixed-capacity particle pool (plain POD struct; zero heap churn).
typedef struct hd2d_particle_pool_t
{
    hd2d_particle_t items[HD2D_PARTICLES_MAX];
    uint32_t count;
    uint32_t write_cursor;
    uint32_t rng_state;
} hd2d_particle_pool_t;

// Vertex build output partitioning all visible particles into <= 2 contiguous draw ranges.
typedef struct hd2d_particle_batch_counts_t
{
    uint32_t alpha_vertices;    // Range [0, alpha_vertices)
    uint32_t additive_vertices; // Range [alpha_vertices, alpha_vertices + additive_vertices)
    uint32_t alpha_particles;
    uint32_t additive_particles;
} hd2d_particle_batch_counts_t;

// Explicit render-pass descriptor for hd2d_particles_gpu_render().
typedef struct hd2d_particle_render_pass_t
{
    uint32_t target_fbo; // Target HDR Scene FBO (0 or current FBO if target_use_current != 0)
    int target_use_current;
    int target_width;
    int target_height;
    float viewport_x;
    float viewport_y;
    float viewport_width;
    float viewport_height;
    float scene_scale;
} hd2d_particle_render_pass_t;

// Render execution summary.
typedef struct hd2d_particle_render_result_t
{
    int draw_calls;        // Strictly <= 2 (0, 1, or 2)
    int rendered_particles;
    int alpha_particles;
    int additive_particles;
    size_t uploaded_bytes; // Exact VBO bytes uploaded in the single glBufferSubData call
} hd2d_particle_render_result_t;

// Self-contained GPU state for the batched particle renderer.
typedef struct hd2d_particles_gpu_t
{
    int initialized;
    int failed;
    uint32_t program;
    uint32_t vao;
    uint32_t vbo;
    size_t vbo_capacity_bytes;
} hd2d_particles_gpu_t;

// Pure-math helper: returns 1 if kind belongs to the additive HDR batch, 0 for alpha batch.
int hd2d_particle_kind_is_additive(uint8_t kind);

// Pure-math helper: resolve pixel-exact logical 1x UO anchor offset & visual archetype
// for any world light fixture (matching CrossUO DrawStaticArt: drawTop = DrawY - (H - 20)).
hd2d_fixture_anchor_t hd2d_particles_resolve_fixture_anchor(
    uint16_t graphic,
    uint8_t light_id,
    uint8_t light_kind,
    float sprite_width_px,
    float sprite_height_px);

// Pure-math helper: compute exact ortho bounds matching HD2DPassHost ApplyWorldViewParamsCallback().
hd2d_particle_ortho_t hd2d_particles_compute_ortho(
    float viewport_x,
    float viewport_y,
    float viewport_width,
    float viewport_height,
    float scene_scale);

// Pool lifecycle & deterministic simulation (pure C11, standalone-testable).
void hd2d_particles_pool_init(hd2d_particle_pool_t *pool);
void hd2d_particles_pool_clear(hd2d_particle_pool_t *pool);
void hd2d_particles_pool_clear_transient(hd2d_particle_pool_t *pool);
// Shift all HD2D_PARTICLE_FLAG_WORLD_PINNED particles by (dx, dy) in logical screen pixels
// so world-anchored effects (lamppost moths, brazier embers) stay locked across camera movement.
void hd2d_particles_pool_shift_world(hd2d_particle_pool_t *pool, float dx, float dy);
// Clear only world-pinned particles (e.g. on map teleport or large camera discontinuity).
void hd2d_particles_pool_clear_world_pinned(hd2d_particle_pool_t *pool);

// Spawn a particle into the fixed-capacity pool (ring-buffer eviction when full).
// Returns 1 if written, 0 on invalid arguments.
int hd2d_particles_pool_spawn(hd2d_particle_pool_t *pool, const hd2d_particle_t *particle);

// Convenience helper: spawn an expanding rain splash ripple at (x, y).
int hd2d_particles_pool_spawn_rain_splash(hd2d_particle_pool_t *pool, float x, float y, float scale);

// Advance all persistent particles by dt_seconds (clamped to <= HD2D_PARTICLES_MAX_DT).
// Purges transient particles from the previous frame and spawns rain splashes on expiring
// rain streaks that carry HD2D_PARTICLE_FLAG_SPAWN_SPLASH.
void hd2d_particles_pool_step(hd2d_particle_pool_t *pool, float dt_seconds);

// Build packed quad vertices partitioned into strictly <= 2 contiguous ranges:
//   [0 .. alpha_vertices) for alpha-blended particles
//   [alpha_vertices .. alpha_vertices + additive_vertices) for additive HDR particles
// Returns total vertex count written.
size_t hd2d_particles_build_vertices(
    const hd2d_particle_pool_t *pool,
    const hd2d_particle_ortho_t *ortho,
    hd2d_particle_vertex_t *out_vertices,
    size_t max_vertices,
    hd2d_particle_batch_counts_t *out_counts);

// Global shared simulation pool used by Weather, GameEffect, GameEffectMoving & HD2DPassHost.
hd2d_particle_pool_t *hd2d_particles_global_pool(void);

// GPU renderer lifecycle & execution (GL3/GLES; clean no-op stubs on GL1/standalone).
int hd2d_particles_gpu_init(hd2d_particles_gpu_t *gpu);
int hd2d_particles_gpu_render(
    hd2d_particles_gpu_t *gpu,
    const hd2d_particle_pool_t *pool,
    const hd2d_particle_render_pass_t *pass,
    hd2d_particle_render_result_t *out_result);
void hd2d_particles_gpu_destroy(hd2d_particles_gpu_t *gpu);

#ifdef __cplusplus
}
#endif

#endif // EXTERNAL_GFX_HD2D_PARTICLES_H
