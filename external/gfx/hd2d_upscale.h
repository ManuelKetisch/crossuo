// SPDX-License-Identifier: AGPL-3.0-or-later

#ifndef EXTERNAL_GFX_HD2D_UPSCALE_H
#define EXTERNAL_GFX_HD2D_UPSCALE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// MOD-014: crisp pixel-art upscaling of the Phase 1 logical-art post-tonemap
// output onto the physical (macOS Retina) swapchain, plus the shared
// logical -> physical pixel-scale math used by the renderer (viewport,
// scissor, circle-of-transparency and screenshot rectangles).

// Sentinel for hd2d_upscale_pass_t::target_fbo meaning "draw into whichever
// FBO is bound when hd2d_upscale_execute() is entered" (window backbuffer 0
// during gameplay, a benchmark target during warm-up).
#define HD2D_UPSCALE_TARGET_CURRENT_FBO 0xFFFFFFFFu

// Largest accepted window pixel density (guards against bogus SDL values).
#define HD2D_PIXEL_SCALE_MAX 8.0f

// Matches xuoassist::ModernUpscaleFilter.
enum hd2d_upscale_filter_t
{
    HD2D_UPSCALE_NEAREST = 0,        // Crisp integer/nearest pixel-art sampling
    HD2D_UPSCALE_SHARP_BILINEAR = 1, // Anti-aliased texel-box filter (default)
    HD2D_UPSCALE_MMPX = 2,           // MMPX 3x3(+) edge-preserving magnifier
    HD2D_UPSCALE_FILTER_COUNT = 3
};

// ---------------------------------------------------------------------------
// Pure math helpers (no GL; available in every build, unit-testable)
// ---------------------------------------------------------------------------

// Out-of-range values fall back to HD2D_UPSCALE_SHARP_BILINEAR.
int hd2d_upscale_sanitize_filter(int filter);

// Stable lowercase name ("nearest", "sharp-bilinear", "mmpx").
const char *hd2d_upscale_filter_name(int filter);

// 1 when source and destination already match 1:1 (no upscale pass needed).
int hd2d_upscale_is_passthrough(int src_width, int src_height, int dst_width, int dst_height);

// NaN/Inf/< 1 -> 1.0f, > HD2D_PIXEL_SCALE_MAX -> HD2D_PIXEL_SCALE_MAX.
float hd2d_pixel_scale_clamp(float scale);

// Rounds a logical coordinate to the nearest physical pixel edge
// (floor(v * scale + 0.5)), symmetric for negative values.
int hd2d_pixel_scale_round(int value, float scale);

// Maps a logical rectangle to physical pixels by rounding both edges, so
// adjacent logical rectangles stay gap-free at fractional densities.
// out_rect = { x, y, width, height } (width/height clamped to >= 0).
void hd2d_pixel_scale_rect(int x, int y, int width, int height, float scale, int out_rect[4]);

// ---------------------------------------------------------------------------
// GPU upscaler
// ---------------------------------------------------------------------------

typedef struct hd2d_upscale_pass_t
{
    // Logical-art RGBA8 source (display-referred, post-tonemap).
    // Note: External textures passed with HD2D_UPSCALE_SHARP_BILINEAR must use
    // GL_LINEAR min/mag filtering (hd2d_upscale_ensure_source() configures this
    // automatically); Nearest and MMPX sample via texelFetch().
    uint32_t src_tex;
    int src_width;       // Source width in texels
    int src_height;      // Source height in texels
    uint32_t target_fbo; // Destination FBO or HD2D_UPSCALE_TARGET_CURRENT_FBO
    int dst_x;           // Destination viewport X (physical, OpenGL bottom-left origin)
    int dst_y;           // Destination viewport Y (physical, OpenGL bottom-left origin)
    int dst_width;       // Destination viewport width (physical pixels)
    int dst_height;      // Destination viewport height (physical pixels)
    int filter;          // hd2d_upscale_filter_t
} hd2d_upscale_pass_t;

typedef struct hd2d_upscale_result_t
{
    int draw_calls;  // Submitted GL draw calls (1 on success)
    int passthrough; // 1 when 1:1 auto-bypass selected the exact-copy program
    int filter_used; // Program actually run (HD2D_UPSCALE_NEAREST on passthrough)
} hd2d_upscale_result_t;

typedef struct hd2d_upscale_t
{
    int initialized;
    int failed;

    uint32_t empty_vao;
    uint32_t progs[HD2D_UPSCALE_FILTER_COUNT];

    // Cached uniform locations per program (zero per-frame lookups).
    int u_src_size[HD2D_UPSCALE_FILTER_COUNT];
    int u_dst_rect[HD2D_UPSCALE_FILTER_COUNT];
    int u_eq_eps[HD2D_UPSCALE_FILTER_COUNT];

    // Owned logical-art RGBA8 intermediate (tone-mapped output before upscale).
    uint32_t src_fbo;
    uint32_t src_tex;
    int src_width;
    int src_height;
} hd2d_upscale_t;

// Compile and link the three upscale programs. Returns 1 on success.
int hd2d_upscale_init(hd2d_upscale_t *state);

// (Re)allocate the owned RGBA8 intermediate when the logical size changes
// (O(1) no-op when unchanged). Returns 1 on success.
int hd2d_upscale_ensure_source(hd2d_upscale_t *state, int width, int height);

// Free only the owned intermediate (e.g. after a 4K benchmark).
void hd2d_upscale_release_source(hd2d_upscale_t *state);

// Run one fullscreen-triangle upscale pass. Preserves caller GL state (FBO,
// viewport, program, VAO, textures on units 0, blend/depth/stencil/scissor,
// color + depth masks). Never touches GL_TEXTURE1 (Render_ArtArrayTexture).
// Returns submitted draw calls (> 0) on success, 0 on failure.
int hd2d_upscale_execute(
    hd2d_upscale_t *state, const hd2d_upscale_pass_t *pass, hd2d_upscale_result_t *out_result);

// Destroy programs, VAO and the owned intermediate (safe to call repeatedly).
void hd2d_upscale_destroy(hd2d_upscale_t *state);

#ifdef __cplusplus
}
#endif

#endif // EXTERNAL_GFX_HD2D_UPSCALE_H
