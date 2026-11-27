// SPDX-License-Identifier: AGPL-3.0-or-later

#ifndef EXTERNAL_GFX_HD2D_POST_TONEMAP_H
#define EXTERNAL_GFX_HD2D_POST_TONEMAP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Maximum mip levels in the GL_RGBA16F Karis/tent bloom pyramid:
// half, 1/4, 1/8, 1/16, 1/32 of scene FBO dimensions.
#define HD2D_BLOOM_MAX_MIPS 5

// Sentinel for hd2d_tonemap_pass_t::target_fbo meaning "composite into whichever
// FBO is currently bound when hd2d_post_tonemap_execute() is entered" (e.g.
// window backbuffer 0 during gameplay, or scratchTarget during warm-up).
#define HD2D_POST_TARGET_CURRENT_FBO 0xFFFFFFFFu

// Visual presets matching xuoassist::ModernVisualPreset.
enum hd2d_visual_preset_t
{
    HD2D_VISUAL_PRESET_CLASSIC = 0,
    HD2D_VISUAL_PRESET_DIORAMA = 1,
    HD2D_VISUAL_PRESET_GOTHIC_CHIAROSCURO = 2
};

// SDL_GPU-shaped explicit uniform/parameter block for bloom + ACES + grading.
typedef struct hd2d_tonemap_params_t
{
    int visual_preset;     // 1 = HD2D_Diorama, 2 = Gothic_Chiaroscuro
    float bloom_threshold; // Soft luminance threshold (default 1.15f)
    float bloom_soft_knee; // Soft knee width (default 0.25f)
    float bloom_intensity; // Additive bloom weight (0.22f Diorama / 0.18f Gothic)
    float filter_radius;   // 3x3 tent upsample radius in source-mip texels (default 1.0f)
    float exposure;        // Pre-ACES exposure calibration
    float saturation;      // Preset color-grading saturation
    float vignette;        // Preset radial vignette strength
    float ghost_strength;  // 0.0f normal, ~0.90f dead/ghost composite
    int has_lightmap;      // 1 if lightmap_tex is bound & multiplied in linear space
    int bypass_bloom;      // 1 to skip bloom passes (e.g. ghost/death screen)
    int scene_is_linear;   // 0 = sRGB-encoded scene sprites (default), 1 = already linear HDR (MOD-011 seam)
} hd2d_tonemap_params_t;

// Explicit render-pass descriptor for hd2d_post_tonemap_execute().
typedef struct hd2d_tonemap_pass_t
{
    uint32_t scene_tex;          // Input HDR scene color texture (GL_RGBA16F)
    uint32_t lightmap_tex;       // Optional additive HDR lightmap (MOD-008), 0 if unused
    uint32_t fallback_white_tex; // Valid 2D texture bound to unused sampler slots
    uint32_t target_fbo;         // Destination FBO or HD2D_POST_TARGET_CURRENT_FBO
    int scene_width;             // Width of scene_tex in pixels
    int scene_height;            // Height of scene_tex in pixels
    int dst_x;                   // Destination viewport X (OpenGL bottom-left origin)
    int dst_y;                   // Destination viewport Y (OpenGL bottom-left origin)
    int dst_width;               // Destination viewport width
    int dst_height;              // Destination viewport height
    hd2d_tonemap_params_t params;
} hd2d_tonemap_pass_t;

// Self-contained GPU state for Karis/tent HDR bloom + ACES filmic tone mapping.
typedef struct hd2d_post_tonemap_t
{
    int initialized;
    int failed;
    int scene_width;
    int scene_height;
    int mip_count;

    uint32_t mip_fbos[HD2D_BLOOM_MAX_MIPS];
    uint32_t mip_texs[HD2D_BLOOM_MAX_MIPS];
    int mip_widths[HD2D_BLOOM_MAX_MIPS];
    int mip_heights[HD2D_BLOOM_MAX_MIPS];

    uint32_t empty_vao;
    uint32_t prog_prefilter;
    uint32_t prog_downsample;
    uint32_t prog_upsample;
    uint32_t prog_composite;

    // Cached uniform locations (resolved once at init; zero per-frame lookups).
    int u_prefilter_texel_size;
    int u_prefilter_params;
    int u_prefilter_scene_linear;

    int u_downsample_texel_size;

    int u_upsample_texel_size;
    int u_upsample_filter_radius;

    int u_composite_flags;
    int u_composite_grade;
    int u_composite_preset;
} hd2d_post_tonemap_t;

// Populate calibrated defaults for a visual preset.
hd2d_tonemap_params_t hd2d_tonemap_default_params(
    int visual_preset, float ghost_strength, int has_lightmap, int bypass_bloom);

// Pure-math helper computing adaptive bloom pyramid dimensions (1..HD2D_BLOOM_MAX_MIPS).
// Returns the number of valid mip levels populated into out_widths / out_heights.
int hd2d_post_tonemap_compute_mips(
    int scene_width,
    int scene_height,
    int out_widths[HD2D_BLOOM_MAX_MIPS],
    int out_heights[HD2D_BLOOM_MAX_MIPS]);

// Compile & link bloom/ACES shader programs and allocate the initial FBO pyramid.
// Returns 1 on success, 0 on failure.
int hd2d_post_tonemap_init(hd2d_post_tonemap_t *state, int scene_width, int scene_height);

// Resize the GL_RGBA16F bloom pyramid if scene dimensions changed (O(1) no-op if unchanged).
// Returns 1 on success, 0 on failure.
int hd2d_post_tonemap_resize(hd2d_post_tonemap_t *state, int scene_width, int scene_height);

// Execute Karis prefilter + Jimenez 13-tap downsample + 3x3 tent upsample +
// ACES filmic tone mapping, chiaroscuro grading & ghost tint composite.
// Preserves caller GL state (FBO, viewport, blend, depth, stencil, scissor, VAO, program, textures).
// Never touches GL_TEXTURE1 (reserved for Render_ArtArrayTexture).
// Returns submitted GL draw call count (> 0) on success, 0 on failure.
int hd2d_post_tonemap_execute(hd2d_post_tonemap_t *state, const hd2d_tonemap_pass_t *pass);

// Destroy all GL shaders, FBOs, textures, and VAO cleanly (safe to call repeatedly).
void hd2d_post_tonemap_destroy(hd2d_post_tonemap_t *state);

#ifdef __cplusplus
}
#endif

#endif // EXTERNAL_GFX_HD2D_POST_TONEMAP_H
