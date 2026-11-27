// SPDX-License-Identifier: AGPL-3.0-or-later

#include "hd2d_post_dof.h"
#include "gfx.h"
#include "glctx.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static float hd2d_dof_clampf(float v, float lo, float hi)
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

static float hd2d_dof_smoothstepf(float edge0, float edge1, float x)
{
    if (edge1 <= edge0)
    {
        return (x >= edge1) ? 1.0f : 0.0f;
    }
    float t = hd2d_dof_clampf((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

hd2d_dof_params_t hd2d_dof_default_params(
    int visual_preset, int dof_enabled, int dof_intensity_pct, int is_ghost_or_death)
{
    hd2d_dof_params_t p;
    memset(&p, 0, sizeof(p));

    int clamped_pct = dof_intensity_pct;
    if (clamped_pct < 0)
    {
        clamped_pct = 0;
    }
    else if (clamped_pct > 100)
    {
        clamped_pct = 100;
    }

    p.visual_preset = (visual_preset == 2) ? 2 : 1;
    p.dof_enabled = (dof_enabled && clamped_pct > 0 && !is_ghost_or_death) ? 1 : 0;
    p.dof_intensity = p.dof_enabled ? ((float)clamped_pct * 0.01f) : 0.0f;

    // Generous 100% sharp center play-plane band (|uv.y - 0.50| <= 0.24).
    p.focus_y = 0.50f;
    p.focus_half_band = 0.24f;
    p.focus_falloff_end = 0.50f;
    p.blur_radius = 1.65f;

    // Client-side horizon fog-of-war dissolves wide-screen edges smoothly (13.5..18.0 tiles).
    p.horizon_start_tiles = 13.5f;
    p.horizon_end_tiles = 18.0f;
    p.has_lightmap = 0;
    p.scene_is_linear = 0;

    if (p.visual_preset == 2)
    {
        // Gothic_Chiaroscuro: deep obsidian-slate mist
        p.haze_color[0] = 0.022f;
        p.haze_color[1] = 0.030f;
        p.haze_color[2] = 0.046f;
        p.haze_strength = 0.18f;
        p.horizon_fog_strength = 0.88f;
    }
    else
    {
        // HD2D_Diorama: warm golden-twilight atmospheric mist
        p.haze_color[0] = 0.16f;
        p.haze_color[1] = 0.14f;
        p.haze_color[2] = 0.12f;
        p.haze_strength = 0.14f;
        p.horizon_fog_strength = 0.78f;
    }

    return p;
}

void hd2d_dof_compute_ortho_view(
    float viewport_x,
    float viewport_y,
    float viewport_width,
    float viewport_height,
    float scene_scale,
    float *out_ortho_span_x,
    float *out_ortho_span_y,
    float *out_focus_u,
    float *out_focus_v)
{
    const float vw = (viewport_width > 1.0f) ? viewport_width : 1.0f;
    const float vh = (viewport_height > 1.0f) ? viewport_height : 1.0f;
    const float s = (scene_scale != 0.0f) ? scene_scale : 1.0f;

    const float right = viewport_x + vw;
    const float needed_h = viewport_y + vh;
    const float scaled_right = right * s;
    const float scaled_left = viewport_x * s - (scaled_right - right);
    const float scaled_bottom = needed_h * s;
    const float scaled_top = viewport_y * s - (scaled_bottom - needed_h);

    float span_x = scaled_right - scaled_left;
    float span_y = scaled_bottom - scaled_top;
    float focus_u = 0.5f;
    float focus_v = 0.5f;

    if (span_x > 1.0f)
    {
        focus_u = hd2d_dof_clampf(((viewport_x + vw * 0.5f) - scaled_left) / span_x, 0.0f, 1.0f);
    }
    else
    {
        span_x = vw;
    }

    if (span_y > 1.0f)
    {
        focus_v = hd2d_dof_clampf((scaled_bottom - (viewport_y + vh * 0.5f)) / span_y, 0.0f, 1.0f);
    }
    else
    {
        span_y = vh;
    }

    if (out_ortho_span_x != NULL) *out_ortho_span_x = span_x;
    if (out_ortho_span_y != NULL) *out_ortho_span_y = span_y;
    if (out_focus_u != NULL) *out_focus_u = focus_u;
    if (out_focus_v != NULL) *out_focus_v = focus_v;
}

int hd2d_dof_should_run_blur(const hd2d_dof_params_t *params)
{
    if (params == NULL)
    {
        return 0;
    }
    return (params->dof_enabled != 0 && params->dof_intensity > 0.0001f) ? 1 : 0;
}

float hd2d_dof_compute_coc(
    float uv_y,
    float focus_y,
    float focus_half_band,
    float focus_falloff_end,
    float intensity)
{
    float clamped_intensity = hd2d_dof_clampf(intensity, 0.0f, 1.0f);
    if (clamped_intensity <= 0.0001f)
    {
        return 0.0f;
    }
    float dist = fabsf(uv_y - focus_y);
    if (dist <= focus_half_band)
    {
        return 0.0f;
    }
    float ramp = hd2d_dof_smoothstepf(focus_half_band, focus_falloff_end, dist);
    return ramp * clamped_intensity;
}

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
    float pixel_luma)
{
    if (ortho_span_x <= 0.0f || ortho_span_y <= 0.0f || fog_strength <= 0.0f)
    {
        return 0.0f;
    }

    // Never lift pure-black cleared dungeon void into a gray rectangle box.
    float void_mask = hd2d_dof_smoothstepf(0.001f, 0.006f, pixel_luma);
    if (void_mask <= 0.0f)
    {
        return 0.0f;
    }

    float px = (uv_x - focus_u) * ortho_span_x;
    float py = (uv_y - focus_v) * ortho_span_y;

    // UO isometric tile metrics: 44px diamond width/height ->
    // Chebyshev distance = (|px| + |py|) / 44, Euclidean = len(px, py) / (22 * sqrt(2)).
    float iso_cheb = (fabsf(px) + fabsf(py)) / 44.0f;
    float iso_euclid = sqrtf(px * px + py * py) / 31.112698f;
    float tile_dist = iso_euclid + (iso_cheb - iso_euclid) * 0.35f;

    float safe_end = (horizon_end_tiles >= horizon_start_tiles + 0.01f)
                         ? horizon_end_tiles
                         : (horizon_start_tiles + 0.01f);
    float ramp = hd2d_dof_smoothstepf(horizon_start_tiles, safe_end, tile_dist);
    return ramp * hd2d_dof_clampf(fog_strength, 0.0f, 1.0f) * void_mask;
}

#if defined(USE_GL3) || defined(USE_GLES)

#ifndef GL_VERTEX_ARRAY_BINDING
#define GL_VERTEX_ARRAY_BINDING 0x85B5
#endif

static const char *kDofFullscreenVertBody =
    "out vec2 vUV;\n"
    "void main()\n"
    "{\n"
    "    vec2 pos;\n"
    "    if (gl_VertexID == 0) pos = vec2(-1.0, -1.0);\n"
    "    else if (gl_VertexID == 1) pos = vec2(3.0, -1.0);\n"
    "    else pos = vec2(-1.0, 3.0);\n"
    "    vUV = pos * 0.5 + 0.5;\n"
    "    gl_Position = vec4(pos, 0.0, 1.0);\n"
    "}\n";

static const char *kDofFragPrecisionHeader =
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
    "precision highp float;\n"
    "#else\n"
    "precision mediump float;\n"
    "#endif\n";

// Pass 1: Linearize + Lightmap multiply once + Atmospheric Depth Haze + Soft Horizon Fog-of-War.
static const char *kLitHazeFragBody =
    "in vec2 vUV;\n"
    "out highp vec4 xuo_fragColor;\n"
    "uniform sampler2D uSceneTex;\n"
    "uniform sampler2D uLightmapTex;\n"
    "uniform vec4 uFlags;\n"         // x=hasLightmap, y=sceneIsLinear, z=focusY, w=hazeStrength
    "uniform vec4 uViewportTiles;\n" // x=orthoSpanX, y=orthoSpanY, z=horizonStart, w=horizonEnd
    "uniform vec4 uMistParams;\n"    // rgb=mistColorLinear, a=horizonFogStrength
    "uniform vec2 uFocusCenter;\n"   // xy=focusUV matching ApplyWorldViewParamsCallback
    "vec3 sanitizeHDR(vec3 c)\n"
    "{\n"
    "    c = vec3(\n"
    "        (isnan(c.r) || isinf(c.r)) ? 0.0 : c.r,\n"
    "        (isnan(c.g) || isinf(c.g)) ? 0.0 : c.g,\n"
    "        (isnan(c.b) || isinf(c.b)) ? 0.0 : c.b);\n"
    "    return clamp(max(c, vec3(0.0)), vec3(0.0), vec3(65504.0));\n"
    "}\n"
    "void main()\n"
    "{\n"
    "    vec3 raw = sanitizeHDR(texture(uSceneTex, vUV).rgb);\n"
    "    vec3 lin = (uFlags.y > 0.5) ? raw : pow(min(raw, vec3(256.0)), vec3(2.2));\n"
    "    if (uFlags.x > 0.5)\n"
    "    {\n"
    "        vec3 lm = clamp(sanitizeHDR(texture(uLightmapTex, vUV).rgb), vec3(0.0), vec3(64.0));\n"
    "        lin *= lm;\n"
    "    }\n"
    "    lin = sanitizeHDR(lin);\n"
    "    float rawLuma = dot(raw, vec3(0.2126, 0.7152, 0.0722));\n"
    "    float litLuma = dot(lin, vec3(0.2126, 0.7152, 0.0722));\n"
    "    float voidMask = smoothstep(0.001, 0.006, max(rawLuma, litLuma));\n"
    "    float dy = abs(vUV.y - uFlags.z);\n"
    "    float farBias = smoothstep(uFlags.z + 0.14, max(uFlags.z + 0.15, 1.0), vUV.y) * 0.55;\n"
    "    float hazeBand = smoothstep(0.22, 0.50, dy) * 0.60 + farBias;\n"
    "    float hazeWeight = clamp(hazeBand, 0.0, 1.0) * uFlags.w * voidMask;\n"
    "    vec2 pxOffset = (vUV - uFocusCenter) * uViewportTiles.xy;\n"
    "    float isoCheb = (abs(pxOffset.x) + abs(pxOffset.y)) / 44.0;\n"
    "    float isoEuclid = length(pxOffset) / 31.112698;\n"
    "    float tileDist = mix(isoEuclid, isoCheb, 0.35);\n"
    "    float horizonWeight = smoothstep(uViewportTiles.z, uViewportTiles.w, tileDist)\n"
    "                        * clamp(uMistParams.a, 0.0, 1.0) * voidMask;\n"
    "    float totalMist = clamp(max(horizonWeight, hazeWeight), 0.0, 0.92);\n"
    "    vec3 outCol = mix(lin, uMistParams.rgb, totalMist);\n"
    "    xuo_fragColor = vec4(sanitizeHDR(outCol), 1.0);\n"
    "}\n";

// Passes 2 & 3 (only when DoF active): Half-res 9-tap separable Gaussian via 5 bilinear taps.
static const char *kBlurFragBody =
    "in vec2 vUV;\n"
    "out highp vec4 xuo_fragColor;\n"
    "uniform sampler2D uSrcTex;\n"
    "uniform vec2 uBlurStep;\n"
    "vec3 sanitizeHDR(vec3 c)\n"
    "{\n"
    "    c = vec3(\n"
    "        (isnan(c.r) || isinf(c.r)) ? 0.0 : c.r,\n"
    "        (isnan(c.g) || isinf(c.g)) ? 0.0 : c.g,\n"
    "        (isnan(c.b) || isinf(c.b)) ? 0.0 : c.b);\n"
    "    return clamp(max(c, vec3(0.0)), vec3(0.0), vec3(65504.0));\n"
    "}\n"
    "void main()\n"
    "{\n"
    "    vec3 acc = sanitizeHDR(texture(uSrcTex, vUV).rgb) * 0.2270270270;\n"
    "    vec2 off1 = uBlurStep * 1.3846153846;\n"
    "    vec2 off2 = uBlurStep * 3.2307692308;\n"
    "    acc += sanitizeHDR(texture(uSrcTex, vUV + off1).rgb) * 0.3162162162;\n"
    "    acc += sanitizeHDR(texture(uSrcTex, vUV - off1).rgb) * 0.3162162162;\n"
    "    acc += sanitizeHDR(texture(uSrcTex, vUV + off2).rgb) * 0.0702702703;\n"
    "    acc += sanitizeHDR(texture(uSrcTex, vUV - off2).rgb) * 0.0702702703;\n"
    "    xuo_fragColor = vec4(sanitizeHDR(acc), 1.0);\n"
    "}\n";

// Pass 4 (only when DoF active): Play-plane tilt-shift CoC blend into pre-tonemap HDR target.
static const char *kDofCombineFragBody =
    "in vec2 vUV;\n"
    "out highp vec4 xuo_fragColor;\n"
    "uniform sampler2D uSharpTex;\n"
    "uniform sampler2D uBlurTex;\n"
    "uniform vec4 uDofParams;\n" // x=focusY, y=focusHalfBand, z=focusFalloffEnd, w=dofIntensity
    "vec3 sanitizeHDR(vec3 c)\n"
    "{\n"
    "    c = vec3(\n"
    "        (isnan(c.r) || isinf(c.r)) ? 0.0 : c.r,\n"
    "        (isnan(c.g) || isinf(c.g)) ? 0.0 : c.g,\n"
    "        (isnan(c.b) || isinf(c.b)) ? 0.0 : c.b);\n"
    "    return clamp(max(c, vec3(0.0)), vec3(0.0), vec3(65504.0));\n"
    "}\n"
    "void main()\n"
    "{\n"
    "    vec3 sharp = sanitizeHDR(texture(uSharpTex, vUV).rgb);\n"
    "    float dist = abs(vUV.y - uDofParams.x);\n"
    "    float coc = smoothstep(uDofParams.y, uDofParams.z, dist) * clamp(uDofParams.w, 0.0, 1.0);\n"
    "    float sharpLuma = dot(sharp, vec3(0.2126, 0.7152, 0.0722));\n"
    "    float voidMask = smoothstep(0.0005, 0.004, sharpLuma);\n"
    "    coc *= voidMask;\n"
    "    vec3 outCol = sharp;\n"
    "    if (coc > 0.0005)\n"
    "    {\n"
    "        vec3 blurred = sanitizeHDR(texture(uBlurTex, vUV).rgb);\n"
    "        outCol = mix(sharp, blurred, coc);\n"
    "    }\n"
    "    xuo_fragColor = vec4(sanitizeHDR(outCol), 1.0);\n"
    "}\n";

static GLuint hd2d_dof_compile_shader(GLenum stage, const char *label, const char *src)
{
    GLuint shader = glCreateShader(stage);
    if (shader == 0)
    {
        return 0;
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
        fprintf(stderr, "hd2d_post_dof: %s compile failed: %s\n", label, log_buf);
        glDeleteShader(shader);
        return 0;
    }

    return shader;
}

static GLuint hd2d_dof_build_program(const char *label, const char *vs_body, const char *fs_body)
{
    const char *ver_line = glctx_shader_version_string();
    if (ver_line == NULL || ver_line[0] == '\0')
    {
        return 0;
    }

    char vs_src[1024];
    char fs_src[6144];
    int vs_len = snprintf(vs_src, sizeof(vs_src), "%s\n%s", ver_line, vs_body);
    int fs_len = snprintf(
        fs_src, sizeof(fs_src), "%s\n%s%s", ver_line, kDofFragPrecisionHeader, fs_body);
    if (vs_len <= 0 || (size_t)vs_len >= sizeof(vs_src) ||
        fs_len <= 0 || (size_t)fs_len >= sizeof(fs_src))
    {
        fprintf(stderr, "hd2d_post_dof: %s shader buffer overflow\n", label);
        return 0;
    }

    GLuint vs = hd2d_dof_compile_shader(GL_VERTEX_SHADER, label, vs_src);
    if (vs == 0)
    {
        return 0;
    }
    GLuint fs = hd2d_dof_compile_shader(GL_FRAGMENT_SHADER, label, fs_src);
    if (fs == 0)
    {
        glDeleteShader(vs);
        return 0;
    }

    GLuint prog = glCreateProgram();
    if (prog == 0)
    {
        glDeleteShader(vs);
        glDeleteShader(fs);
        return 0;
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
        fprintf(stderr, "hd2d_post_dof: %s link failed: %s\n", label, log_buf);
        glDeleteProgram(prog);
        return 0;
    }

    return prog;
}

static int hd2d_dof_validate_program(const char *label, GLuint prog, GLuint validation_vao)
{
    GLint saved_vao = 0;
    int rebound = 0;
    if (glctx_caps_get()->has_vao && validation_vao != 0)
    {
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &saved_vao);
        if ((GLuint)saved_vao != validation_vao)
        {
            glBindVertexArray(validation_vao);
            rebound = 1;
        }
    }

    glValidateProgram(prog);
    GLint ok = GL_FALSE;
    glGetProgramiv(prog, GL_VALIDATE_STATUS, &ok);
    if (ok != GL_TRUE)
    {
        char log_buf[1024];
        memset(log_buf, 0, sizeof(log_buf));
        glGetProgramInfoLog(prog, (GLsizei)(sizeof(log_buf) - 1), NULL, log_buf);
        fprintf(stderr, "hd2d_post_dof: %s validate failed: %s\n", label, log_buf);
    }

    if (rebound)
    {
        glBindVertexArray((GLuint)saved_vao);
    }
    return ok == GL_TRUE ? 1 : 0;
}

static int hd2d_dof_create_rt(int width, int height, uint32_t *out_fbo, uint32_t *out_tex)
{
    GLuint tex = 0;
    GLuint fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(
        GL_TEXTURE_2D,
        0,
        GL_RGBA16F,
        width,
        height,
        0,
        GL_RGBA,
        GL_HALF_FLOAT,
        NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);

    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    *out_tex = (uint32_t)tex;
    *out_fbo = (uint32_t)fbo;

    if (status != GL_FRAMEBUFFER_COMPLETE)
    {
        fprintf(
            stderr,
            "hd2d_post_dof: incomplete GL_RGBA16F FBO (%dx%d) status=0x%04x\n",
            width,
            height,
            (unsigned int)status);
        return 0;
    }
    return 1;
}

static void hd2d_dof_destroy_targets(hd2d_post_dof_t *state)
{
    if (state == NULL)
    {
        return;
    }

    if (SDL_GL_GetCurrentContext() != NULL)
    {
        const uint32_t fbos[4] = {
            state->lit_fbo, state->blur_fbo_a, state->blur_fbo_b, state->out_fbo
        };
        const uint32_t texs[4] = {
            state->lit_tex, state->blur_tex_a, state->blur_tex_b, state->out_tex
        };
        for (int i = 0; i < 4; ++i)
        {
            if (fbos[i] != 0)
            {
                GLuint fbo = (GLuint)fbos[i];
                glDeleteFramebuffers(1, &fbo);
            }
            if (texs[i] != 0)
            {
                GLuint tex = (GLuint)texs[i];
                glDeleteTextures(1, &tex);
            }
        }
    }

    state->lit_fbo = 0;
    state->lit_tex = 0;
    state->blur_fbo_a = 0;
    state->blur_tex_a = 0;
    state->blur_fbo_b = 0;
    state->blur_tex_b = 0;
    state->out_fbo = 0;
    state->out_tex = 0;
    state->scene_width = 0;
    state->scene_height = 0;
    state->half_width = 0;
    state->half_height = 0;
}

static int hd2d_dof_allocate_targets(hd2d_post_dof_t *state, int scene_width, int scene_height)
{
    if (scene_width <= 0 || scene_height <= 0)
    {
        return 0;
    }

    int half_w = scene_width / 2;
    int half_h = scene_height / 2;
    if (half_w < 1)
    {
        half_w = 1;
    }
    if (half_h < 1)
    {
        half_h = 1;
    }

    GLint saved_fbo = 0;
    GLint saved_active = GL_TEXTURE0;
    GLint saved_tex = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &saved_fbo);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &saved_active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &saved_tex);

    hd2d_dof_destroy_targets(state);

    int ok = 1;
    ok = ok && hd2d_dof_create_rt(scene_width, scene_height, &state->lit_fbo, &state->lit_tex);
    ok = ok && hd2d_dof_create_rt(half_w, half_h, &state->blur_fbo_a, &state->blur_tex_a);
    ok = ok && hd2d_dof_create_rt(half_w, half_h, &state->blur_fbo_b, &state->blur_tex_b);
    ok = ok && hd2d_dof_create_rt(scene_width, scene_height, &state->out_fbo, &state->out_tex);

    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)saved_fbo);
    glBindTexture(GL_TEXTURE_2D, (GLuint)saved_tex);
    glActiveTexture((GLenum)saved_active);

    if (!ok)
    {
        hd2d_dof_destroy_targets(state);
        return 0;
    }

    state->scene_width = scene_width;
    state->scene_height = scene_height;
    state->half_width = half_w;
    state->half_height = half_h;
    return 1;
}

int hd2d_post_dof_init(hd2d_post_dof_t *state, int scene_width, int scene_height)
{
    if (state == NULL)
    {
        return 0;
    }
    if (state->initialized)
    {
        return hd2d_post_dof_resize(state, scene_width, scene_height);
    }
    if (state->failed || SDL_GL_GetCurrentContext() == NULL)
    {
        return 0;
    }

    memset(state, 0, sizeof(*state));

    GLint saved_prog = 0;
    GLint saved_vao = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &saved_prog);
    if (glctx_caps_get()->has_vao)
    {
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &saved_vao);
        GLuint vao = 0;
        glGenVertexArrays(1, &vao);
        state->empty_vao = (uint32_t)vao;
    }

    state->prog_lit_haze = (uint32_t)hd2d_dof_build_program(
        "lit_haze", kDofFullscreenVertBody, kLitHazeFragBody);
    state->prog_blur = (uint32_t)hd2d_dof_build_program(
        "dof_blur", kDofFullscreenVertBody, kBlurFragBody);
    state->prog_combine = (uint32_t)hd2d_dof_build_program(
        "dof_combine", kDofFullscreenVertBody, kDofCombineFragBody);

    if (state->prog_lit_haze == 0 || state->prog_blur == 0 || state->prog_combine == 0)
    {
        hd2d_post_dof_destroy(state);
        state->failed = 1;
        glUseProgram((GLuint)saved_prog);
        if (glctx_caps_get()->has_vao)
        {
            glBindVertexArray((GLuint)saved_vao);
        }
        return 0;
    }

    // Assign sampler texture units once (unit 1 is NEVER used; reserved for Render_ArtArrayTexture).
    glUseProgram((GLuint)state->prog_lit_haze);
    {
        GLint u_scene = glGetUniformLocation((GLuint)state->prog_lit_haze, "uSceneTex");
        GLint u_lm = glGetUniformLocation((GLuint)state->prog_lit_haze, "uLightmapTex");
        if (u_scene >= 0) glUniform1i(u_scene, 0);
        if (u_lm >= 0) glUniform1i(u_lm, 2);
        state->u_haze_flags =
            glGetUniformLocation((GLuint)state->prog_lit_haze, "uFlags");
        state->u_haze_viewport_tiles =
            glGetUniformLocation((GLuint)state->prog_lit_haze, "uViewportTiles");
        state->u_haze_mist_params =
            glGetUniformLocation((GLuint)state->prog_lit_haze, "uMistParams");
        state->u_haze_focus_center =
            glGetUniformLocation((GLuint)state->prog_lit_haze, "uFocusCenter");
    }

    glUseProgram((GLuint)state->prog_blur);
    {
        GLint u_src = glGetUniformLocation((GLuint)state->prog_blur, "uSrcTex");
        if (u_src >= 0) glUniform1i(u_src, 0);
        state->u_blur_step =
            glGetUniformLocation((GLuint)state->prog_blur, "uBlurStep");
    }

    glUseProgram((GLuint)state->prog_combine);
    {
        GLint u_sharp = glGetUniformLocation((GLuint)state->prog_combine, "uSharpTex");
        GLint u_blur = glGetUniformLocation((GLuint)state->prog_combine, "uBlurTex");
        if (u_sharp >= 0) glUniform1i(u_sharp, 0);
        if (u_blur >= 0) glUniform1i(u_blur, 2);
        state->u_combine_dof_params =
            glGetUniformLocation((GLuint)state->prog_combine, "uDofParams");
    }

    int valid = 1;
    valid = valid && hd2d_dof_validate_program(
                         "lit_haze", (GLuint)state->prog_lit_haze, (GLuint)state->empty_vao);
    valid = valid && hd2d_dof_validate_program(
                         "dof_blur", (GLuint)state->prog_blur, (GLuint)state->empty_vao);
    valid = valid && hd2d_dof_validate_program(
                         "dof_combine", (GLuint)state->prog_combine, (GLuint)state->empty_vao);

    glUseProgram((GLuint)saved_prog);
    if (glctx_caps_get()->has_vao)
    {
        glBindVertexArray((GLuint)saved_vao);
    }

    if (!valid)
    {
        hd2d_post_dof_destroy(state);
        state->failed = 1;
        return 0;
    }

    state->initialized = 1;

    if (scene_width > 0 && scene_height > 0)
    {
        if (!hd2d_dof_allocate_targets(state, scene_width, scene_height))
        {
            hd2d_post_dof_destroy(state);
            state->failed = 1;
            return 0;
        }
    }

    return 1;
}

int hd2d_post_dof_resize(hd2d_post_dof_t *state, int scene_width, int scene_height)
{
    if (state == NULL || !state->initialized || scene_width <= 0 || scene_height <= 0)
    {
        return 0;
    }
    if (state->scene_width == scene_width && state->scene_height == scene_height &&
        state->lit_fbo != 0 && state->out_fbo != 0)
    {
        return 1;
    }
    return hd2d_dof_allocate_targets(state, scene_width, scene_height);
}

int hd2d_post_dof_execute(
    hd2d_post_dof_t *state,
    const hd2d_dof_pass_t *pass,
    hd2d_dof_result_t *out_result)
{
    if (out_result != NULL)
    {
        memset(out_result, 0, sizeof(*out_result));
    }

    if (state == NULL || pass == NULL || !state->initialized || pass->scene_tex == 0 ||
        pass->scene_width <= 0 || pass->scene_height <= 0)
    {
        return 0;
    }

    if (state->scene_width != pass->scene_width || state->scene_height != pass->scene_height ||
        state->lit_fbo == 0 || state->out_fbo == 0)
    {
        if (!hd2d_post_dof_resize(state, pass->scene_width, pass->scene_height))
        {
            return 0;
        }
    }

    // Save caller GL state completely (never touching GL_TEXTURE1).
    GLint saved_fbo = 0;
    GLint saved_vp[4] = { 0, 0, 0, 0 };
    GLint saved_prog = 0;
    GLint saved_vao = 0;
    GLint saved_active_tex = GL_TEXTURE0;
    GLint saved_tex0 = 0;
    GLint saved_tex2 = 0;
    GLboolean saved_depth = glIsEnabled(GL_DEPTH_TEST);
    GLboolean saved_stencil = glIsEnabled(GL_STENCIL_TEST);
    GLboolean saved_blend = glIsEnabled(GL_BLEND);
    GLboolean saved_scissor = glIsEnabled(GL_SCISSOR_TEST);
    GLboolean saved_cull = glIsEnabled(GL_CULL_FACE);
    GLboolean saved_color_mask[4] = { GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
    GLboolean saved_depth_mask = GL_TRUE;

    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &saved_fbo);
    glGetIntegerv(GL_VIEWPORT, saved_vp);
    glGetIntegerv(GL_CURRENT_PROGRAM, &saved_prog);
    if (glctx_caps_get()->has_vao)
    {
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &saved_vao);
    }
    glGetIntegerv(GL_ACTIVE_TEXTURE, &saved_active_tex);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &saved_tex0);
    glActiveTexture(GL_TEXTURE2);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &saved_tex2);
    glGetBooleanv(GL_COLOR_WRITEMASK, saved_color_mask);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &saved_depth_mask);

    const GLuint fallback_tex =
        (pass->fallback_white_tex != 0) ? (GLuint)pass->fallback_white_tex : (GLuint)pass->scene_tex;
    const int has_lm =
        (!pass->params.scene_is_linear && pass->params.has_lightmap && pass->lightmap_tex != 0) ? 1 : 0;
    const GLuint lm_tex = has_lm ? (GLuint)pass->lightmap_tex : fallback_tex;
    const int run_blur = hd2d_dof_should_run_blur(&pass->params);

    const float ortho_span_x = (pass->ortho_span_x > 1.0f)
                                   ? pass->ortho_span_x
                                   : (float)pass->scene_width;
    const float ortho_span_y = (pass->ortho_span_y > 1.0f)
                                   ? pass->ortho_span_y
                                   : (float)pass->scene_height;
    const float focus_u = hd2d_dof_clampf(pass->focus_u, 0.0f, 1.0f);
    const float focus_v = hd2d_dof_clampf(pass->focus_v, 0.0f, 1.0f);
    const float horizon_start = pass->params.horizon_start_tiles;
    const float horizon_end = (pass->params.horizon_end_tiles >= horizon_start + 0.01f)
                                  ? pass->params.horizon_end_tiles
                                  : (horizon_start + 0.01f);
    const float focus_half = hd2d_dof_clampf(pass->params.focus_half_band, 0.0f, 0.99f);
    const float focus_end = (pass->params.focus_falloff_end >= focus_half + 0.01f)
                                ? pass->params.focus_falloff_end
                                : (focus_half + 0.01f);

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_FALSE);

    if (glctx_caps_get()->has_vao && state->empty_vao != 0)
    {
        glBindVertexArray((GLuint)state->empty_vao);
    }

    int draw_calls = 0;
    int blur_passes = 0;

    // Pass 1: Linearize + Lightmap multiply + Atmospheric Depth Haze + Soft Horizon Fog-of-War.
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)state->lit_fbo);
    glViewport(0, 0, state->scene_width, state->scene_height);
    glUseProgram((GLuint)state->prog_lit_haze);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, (GLuint)pass->scene_tex);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, lm_tex);

    if (state->u_haze_flags >= 0)
    {
        glUniform4f(
            state->u_haze_flags,
            has_lm ? 1.0f : 0.0f,
            pass->params.scene_is_linear ? 1.0f : 0.0f,
            focus_v,
            pass->params.haze_strength);
    }
    if (state->u_haze_viewport_tiles >= 0)
    {
        glUniform4f(
            state->u_haze_viewport_tiles,
            ortho_span_x,
            ortho_span_y,
            horizon_start,
            horizon_end);
    }
    if (state->u_haze_mist_params >= 0)
    {
        glUniform4f(
            state->u_haze_mist_params,
            pass->params.haze_color[0],
            pass->params.haze_color[1],
            pass->params.haze_color[2],
            pass->params.horizon_fog_strength);
    }
    if (state->u_haze_focus_center >= 0)
    {
        glUniform2f(state->u_haze_focus_center, focus_u, focus_v);
    }

    glDrawArrays(GL_TRIANGLES, 0, 3);
    ++draw_calls;

    uint32_t final_tex = state->lit_tex;

    // Zero-cost blur skip: only run half-res separable H+V blur + combine when DoF is active.
    if (run_blur)
    {
        const float radius = (pass->params.blur_radius > 0.1f) ? pass->params.blur_radius : 1.65f;
        const float half_inv_w = 1.0f / (float)state->half_width;
        const float half_inv_h = 1.0f / (float)state->half_height;

        // Pass 2: Horizontal separable blur (lit_tex -> blur_fbo_a at half resolution).
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)state->blur_fbo_a);
        glViewport(0, 0, state->half_width, state->half_height);
        glUseProgram((GLuint)state->prog_blur);

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, (GLuint)state->lit_tex);
        if (state->u_blur_step >= 0)
        {
            glUniform2f(state->u_blur_step, radius * half_inv_w, 0.0f);
        }
        glDrawArrays(GL_TRIANGLES, 0, 3);
        ++draw_calls;
        ++blur_passes;

        // Pass 3: Vertical separable blur (blur_tex_a -> blur_fbo_b at half resolution).
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)state->blur_fbo_b);
        glViewport(0, 0, state->half_width, state->half_height);
        glBindTexture(GL_TEXTURE_2D, (GLuint)state->blur_tex_a);
        if (state->u_blur_step >= 0)
        {
            glUniform2f(state->u_blur_step, 0.0f, radius * half_inv_h);
        }
        glDrawArrays(GL_TRIANGLES, 0, 3);
        ++draw_calls;
        ++blur_passes;

        // Pass 4: Full-res tilt-shift CoC combine (lit_tex + blur_tex_b -> out_fbo).
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)state->out_fbo);
        glViewport(0, 0, state->scene_width, state->scene_height);
        glUseProgram((GLuint)state->prog_combine);

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, (GLuint)state->lit_tex);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, (GLuint)state->blur_tex_b);
        if (state->u_combine_dof_params >= 0)
        {
            glUniform4f(
                state->u_combine_dof_params,
                focus_v,
                focus_half,
                focus_end,
                pass->params.dof_intensity);
        }
        glDrawArrays(GL_TRIANGLES, 0, 3);
        ++draw_calls;

        final_tex = state->out_tex;
    }

    // Restore caller GL state completely.
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)saved_fbo);
    glViewport(saved_vp[0], saved_vp[1], saved_vp[2], saved_vp[3]);
    glUseProgram((GLuint)saved_prog);
    if (glctx_caps_get()->has_vao)
    {
        glBindVertexArray((GLuint)saved_vao);
    }

    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, (GLuint)saved_tex2);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, (GLuint)saved_tex0);
    glActiveTexture((GLenum)saved_active_tex);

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
        out_result->output_tex = final_tex;
        out_result->draw_calls = draw_calls;
        out_result->blur_passes = blur_passes;
    }

    return 1;
}

void hd2d_post_dof_destroy(hd2d_post_dof_t *state)
{
    if (state == NULL)
    {
        return;
    }

    hd2d_dof_destroy_targets(state);

    if (SDL_GL_GetCurrentContext() != NULL)
    {
        if (state->prog_lit_haze != 0)
        {
            glDeleteProgram((GLuint)state->prog_lit_haze);
        }
        if (state->prog_blur != 0)
        {
            glDeleteProgram((GLuint)state->prog_blur);
        }
        if (state->prog_combine != 0)
        {
            glDeleteProgram((GLuint)state->prog_combine);
        }
        if (glctx_caps_get()->has_vao && state->empty_vao != 0)
        {
            GLuint vao = (GLuint)state->empty_vao;
            glDeleteVertexArrays(1, &vao);
        }
    }

    memset(state, 0, sizeof(*state));
}

#else // !(defined(USE_GL3) || defined(USE_GLES))

int hd2d_post_dof_init(hd2d_post_dof_t *state, int scene_width, int scene_height)
{
    (void)state;
    (void)scene_width;
    (void)scene_height;
    return 0;
}

int hd2d_post_dof_resize(hd2d_post_dof_t *state, int scene_width, int scene_height)
{
    (void)state;
    (void)scene_width;
    (void)scene_height;
    return 0;
}

int hd2d_post_dof_execute(
    hd2d_post_dof_t *state,
    const hd2d_dof_pass_t *pass,
    hd2d_dof_result_t *out_result)
{
    (void)state;
    (void)pass;
    if (out_result != NULL)
    {
        memset(out_result, 0, sizeof(*out_result));
    }
    return 0;
}

void hd2d_post_dof_destroy(hd2d_post_dof_t *state)
{
    if (state != NULL)
    {
        memset(state, 0, sizeof(*state));
    }
}

#endif // defined(USE_GL3) || defined(USE_GLES)
