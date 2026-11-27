// SPDX-License-Identifier: AGPL-3.0-or-later

#ifndef EXTERNAL_GFX_HD2D_POST_DOF_H
#define EXTERNAL_GFX_HD2D_POST_DOF_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Explicit uniform/parameter block for play-plane tilt-shift DoF, atmospheric
// depth haze, and client-side soft horizon fog-of-war (MOD-011).
typedef struct hd2d_dof_params_t
{
    int visual_preset;          // 1 = HD2D_Diorama, 2 = Gothic_Chiaroscuro
    int dof_enabled;            // 1 if DoF blur is active, 0 to skip blur passes completely
    float dof_intensity;        // 0.0f..1.0f (derived from ModernConfig::DoFIntensity / 100.0f)
    float focus_y;              // Normalized screen Y of player's isometric play-plane (default 0.50f)
    float focus_half_band;      // Half-height of 100% sharp center combat band (default 0.24f)
    float focus_falloff_end;    // Distance from focus_y where CoC reaches 1.0 (default 0.50f)
    float blur_radius;          // Separable half-res Gaussian step scale in half-res texels
    float haze_color[3];        // Linear RGB atmospheric mist color (preset-motivated)
    float haze_strength;        // Atmospheric depth haze weight (0.0f..1.0f)
    float horizon_start_tiles;  // Isometric tile distance where horizon fog begins (default 13.5f)
    float horizon_end_tiles;    // Isometric tile distance where horizon fog peaks (default 18.0f)
    float horizon_fog_strength; // Maximum horizon mist opacity on non-void pixels (0.0f..1.0f)
    int has_lightmap;           // 1 if lightmap_tex is bound & multiplied in linear space
    int scene_is_linear;        // 0 = sRGB-encoded scene sprites, 1 = already linear HDR
} hd2d_dof_params_t;

// Explicit render-pass descriptor for hd2d_post_dof_execute().
typedef struct hd2d_dof_pass_t
{
    uint32_t scene_tex;          // Input HDR scene color texture (GL_RGBA16F)
    uint32_t lightmap_tex;       // Optional additive HDR lightmap (MOD-008), 0 if unused
    uint32_t fallback_white_tex; // Valid 2D texture bound to unused sampler slots
    int scene_width;             // Width of scene_tex in pixels
    int scene_height;            // Height of scene_tex in pixels
    float ortho_span_x;          // Exact world-space ortho horizontal span (UO logical pixels)
    float ortho_span_y;          // Exact world-space ortho vertical span (UO logical pixels)
    float focus_u;               // Normalized player focus U in [0, 1] (default 0.5f)
    float focus_v;               // Normalized player focus V in [0, 1] (default 0.5f)
    hd2d_dof_params_t params;
} hd2d_dof_pass_t;

// Execution summary returned by hd2d_post_dof_execute().
typedef struct hd2d_dof_result_t
{
    uint32_t output_tex; // Linear HDR GL_RGBA16F texture for MOD-009 (0 on failure)
    int draw_calls;      // Total GL draw calls submitted
    int blur_passes;     // 0 when DoF blur skipped, 2 when half-res H+V blur ran
} hd2d_dof_result_t;

// Self-contained GPU state for play-plane DoF, depth haze & horizon fog-of-war.
typedef struct hd2d_post_dof_t
{
    int initialized;
    int failed;
    int scene_width;
    int scene_height;
    int half_width;
    int half_height;

    // Full-resolution linear lit + hazed + horizon-fogged HDR buffer.
    uint32_t lit_fbo;
    uint32_t lit_tex;

    // Half-resolution separable blur ping-pong targets (only written when DoF active).
    uint32_t blur_fbo_a;
    uint32_t blur_tex_a;
    uint32_t blur_fbo_b;
    uint32_t blur_tex_b;

    // Full-resolution final DoF-blended linear HDR target (only written when DoF active).
    uint32_t out_fbo;
    uint32_t out_tex;

    uint32_t empty_vao;
    uint32_t prog_lit_haze;
    uint32_t prog_blur;
    uint32_t prog_combine;

    // Cached uniform locations (resolved once at init; zero per-frame lookups).
    int u_haze_flags;
    int u_haze_viewport_tiles;
    int u_haze_mist_params;
    int u_haze_focus_center;

    int u_blur_step;

    int u_combine_dof_params;
} hd2d_post_dof_t;

// Populate calibrated defaults for a visual preset and DoF configuration.
// Ghost/death mode automatically disables DoF blur while preserving clean haze/fog.
hd2d_dof_params_t hd2d_dof_default_params(
    int visual_preset, int dof_enabled, int dof_intensity_pct, int is_ghost_or_death);

// Pure-math helper computing exact world-space orthographic span (UO logical pixels)
// and normalized player focus UV matching ApplyWorldViewParamsCallback().
void hd2d_dof_compute_ortho_view(
    float viewport_x,
    float viewport_y,
    float viewport_width,
    float viewport_height,
    float scene_scale,
    float *out_ortho_span_x,
    float *out_ortho_span_y,
    float *out_focus_u,
    float *out_focus_v);

// Pure-math helper returning 1 iff separable DoF blur passes should execute.
// Returns 0 whenever !dof_enabled or dof_intensity <= 0 (0 ms blur cost).
int hd2d_dof_should_run_blur(const hd2d_dof_params_t *params);

// Pure-math helper mirroring the GLSL tilt-shift Circle-of-Confusion (CoC) curve.
// Returns 0.0f across the entire center combat band |uv_y - focus_y| <= focus_half_band.
float hd2d_dof_compute_coc(
    float uv_y,
    float focus_y,
    float focus_half_band,
    float focus_falloff_end,
    float intensity);

// Pure-math helper mirroring the GLSL client-side isometric horizon fog-of-war curve.
// Pure-black cleared dungeon void pixels (pixel_luma < 0.001f) always return 0.0f.
float hd2d_dof_compute_horizon_fog(
    float uv_x,
    float uv_y,
    float ortho_span_x,
    float ortho_span_y,
    float focus_u,
    float focus_v,
    float horizon_start_tiles,
    float horizon_end_tiles,
    float fog_strength,
    float pixel_luma);

// Compile & link DoF/haze shader programs and allocate initial GL_RGBA16F targets.
// Returns 1 on success, 0 on failure.
int hd2d_post_dof_init(hd2d_post_dof_t *state, int scene_width, int scene_height);

// Resize GL_RGBA16F targets if scene dimensions changed (O(1) no-op if unchanged).
// Returns 1 on success, 0 on failure.
int hd2d_post_dof_resize(hd2d_post_dof_t *state, int scene_width, int scene_height);

// Execute linearize + lightmap + haze + horizon fog, plus optional half-res
// separable tilt-shift DoF blur & combine when DoF is enabled and intensity > 0.
// Preserves all caller GL state; never touches GL_TEXTURE1.
// Returns 1 on success, 0 on failure.
int hd2d_post_dof_execute(
    hd2d_post_dof_t *state,
    const hd2d_dof_pass_t *pass,
    hd2d_dof_result_t *out_result);

// Destroy all GL shaders, FBOs, textures, and VAO cleanly (safe to call repeatedly).
void hd2d_post_dof_destroy(hd2d_post_dof_t *state);

#ifdef __cplusplus
}
#endif

#endif // EXTERNAL_GFX_HD2D_POST_DOF_H
