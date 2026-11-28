// SPDX-License-Identifier: AGPL-3.0-or-later

#include "hd2d_upscale.h"
#include "gfx.h"
#include "glctx.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// Pure math helpers (compiled in all builds, including GL1 and unit tests)
// ---------------------------------------------------------------------------

int hd2d_upscale_sanitize_filter(int filter)
{
    if (filter < HD2D_UPSCALE_NEAREST || filter >= HD2D_UPSCALE_FILTER_COUNT)
    {
        return HD2D_UPSCALE_SHARP_BILINEAR;
    }
    return filter;
}

const char *hd2d_upscale_filter_name(int filter)
{
    switch (hd2d_upscale_sanitize_filter(filter))
    {
        case HD2D_UPSCALE_NEAREST:
            return "nearest";
        case HD2D_UPSCALE_MMPX:
            return "mmpx";
        case HD2D_UPSCALE_SHARP_BILINEAR:
        default:
            return "sharp-bilinear";
    }
}

int hd2d_upscale_is_passthrough(int src_width, int src_height, int dst_width, int dst_height)
{
    if (src_width <= 0 || src_height <= 0 || dst_width <= 0 || dst_height <= 0)
    {
        return 0;
    }
    return (src_width == dst_width && src_height == dst_height) ? 1 : 0;
}

float hd2d_pixel_scale_clamp(float scale)
{
    if (!isfinite(scale) || scale < 1.0f)
    {
        return 1.0f;
    }
    if (scale > HD2D_PIXEL_SCALE_MAX)
    {
        return HD2D_PIXEL_SCALE_MAX;
    }
    return scale;
}

int hd2d_pixel_scale_round(int value, float scale)
{
    const float s = hd2d_pixel_scale_clamp(scale);
    const double scaled = (double)value * (double)s;
    if (scaled >= 0.0)
    {
        return (int)floor(scaled + 0.5);
    }
    return (int)ceil(scaled - 0.5);
}

void hd2d_pixel_scale_rect(int x, int y, int width, int height, float scale, int out_rect[4])
{
    if (out_rect == NULL)
    {
        return;
    }
    const int x0 = hd2d_pixel_scale_round(x, scale);
    const int y0 = hd2d_pixel_scale_round(y, scale);
    const int x1 = hd2d_pixel_scale_round(x + width, scale);
    const int y1 = hd2d_pixel_scale_round(y + height, scale);
    out_rect[0] = x0;
    out_rect[1] = y0;
    out_rect[2] = (x1 > x0) ? (x1 - x0) : 0;
    out_rect[3] = (y1 > y0) ? (y1 - y0) : 0;
}

#if defined(USE_GL3) || defined(USE_GLES)

#ifndef GL_VERTEX_ARRAY_BINDING
#define GL_VERTEX_ARRAY_BINDING 0x85B5
#endif

static const char *kFullscreenVertBody =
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

static const char *kFragPrecisionHeader =
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
    "precision highp float;\n"
    "#else\n"
    "precision mediump float;\n"
    "#endif\n";

// Mode 0: Crisp Nearest / Exact 1:1 Passthrough
static const char *kNearestFragBody =
    "in vec2 vUV;\n"
    "out highp vec4 xuo_fragColor;\n"
    "uniform sampler2D uSrcTex;\n"
    "uniform vec2 uSrcSize;\n"
    "float sanitizeComp(float v)\n"
    "{\n"
    "    return (isnan(v) || isinf(v)) ? 0.0 : clamp(v, 0.0, 1.0);\n"
    "}\n"
    "vec3 sanitizeRGB(vec3 c)\n"
    "{\n"
    "    return vec3(sanitizeComp(c.r), sanitizeComp(c.g), sanitizeComp(c.b));\n"
    "}\n"
    "void main()\n"
    "{\n"
    "    ivec2 maxCoord = max(ivec2(uSrcSize) - ivec2(1), ivec2(0));\n"
    "    ivec2 coord = clamp(ivec2(floor(vUV * uSrcSize)), ivec2(0), maxCoord);\n"
    "    vec3 col = sanitizeRGB(texelFetch(uSrcTex, coord, 0).rgb);\n"
    "    xuo_fragColor = vec4(col, 1.0);\n"
    "}\n";

// Mode 1: Sharp-Bilinear anti-aliased sub-pixel box filter.
// Produces exact crisp blocks at integer ratios (e.g. 2x Retina) while
// preventing shimmering at fractional Retina/zoom ratios via a 1-dest-pixel
// linear transition band across texel edges.
static const char *kSharpBilinearFragBody =
    "in vec2 vUV;\n"
    "out highp vec4 xuo_fragColor;\n"
    "uniform sampler2D uSrcTex;\n"
    "uniform vec2 uSrcSize;\n"
    "uniform vec4 uDstRect;\n"
    "float sanitizeComp(float v)\n"
    "{\n"
    "    return (isnan(v) || isinf(v)) ? 0.0 : clamp(v, 0.0, 1.0);\n"
    "}\n"
    "vec3 sanitizeRGB(vec3 c)\n"
    "{\n"
    "    return vec3(sanitizeComp(c.r), sanitizeComp(c.g), sanitizeComp(c.b));\n"
    "}\n"
    "void main()\n"
    "{\n"
    "    vec2 safeSrc = max(uSrcSize, vec2(1.0));\n"
    "    vec2 safeDst = max(uDstRect.zw, vec2(1.0));\n"
    "    vec2 scale = max(safeDst / safeSrc, vec2(1.0));\n"
    "    vec2 sharpScale = max(scale * 0.70, vec2(1.0));\n"
    "    vec2 texelPos = vUV * safeSrc;\n"
    "    vec2 p = texelPos - vec2(0.5);\n"
    "    vec2 base = floor(p);\n"
    "    vec2 f = p - base;\n"
    "    vec2 w = clamp((f - vec2(0.5)) * sharpScale + vec2(0.5), vec2(0.0), vec2(1.0));\n"
    "    vec2 halfTexel = vec2(0.5) / safeSrc;\n"
    "    vec2 uv = clamp((base + vec2(0.5) + w) / safeSrc, halfTexel, vec2(1.0) - halfTexel);\n"
    "    vec3 col = sanitizeRGB(texture(uSrcTex, uv).rgb);\n"
    "    xuo_fragColor = vec4(col, 1.0);\n"
    "}\n";

// Mode 2: MMPX (McGuire & Mara 2021) edge-preserving pixel-art magnifier.
// Evaluates the 3x3 neighborhood (A..I) + diamond context (P,Q,R,S) to produce
// crisp 2x sub-pixels (J,K,L,M) with diagonal slopes and intersection guards,
// then resolves the output pixel with sharp-bilinear sub-quadrant alignment so
// both integer 2x Retina and fractional scale ratios remain shimmer-free.
static const char *kMmpxFragBody =
    "in vec2 vUV;\n"
    "out highp vec4 xuo_fragColor;\n"
    "uniform sampler2D uSrcTex;\n"
    "uniform vec2 uSrcSize;\n"
    "uniform vec4 uDstRect;\n"
    "uniform float uEqEps;\n"
    "float sanitizeComp(float v)\n"
    "{\n"
    "    return (isnan(v) || isinf(v)) ? 0.0 : clamp(v, 0.0, 1.0);\n"
    "}\n"
    "vec3 sanitizeRGB(vec3 c)\n"
    "{\n"
    "    return vec3(sanitizeComp(c.r), sanitizeComp(c.g), sanitizeComp(c.b));\n"
    "}\n"
    "vec3 fetchSrc(ivec2 coord, ivec2 maxCoord)\n"
    "{\n"
    "    return sanitizeRGB(texelFetch(uSrcTex, clamp(coord, ivec2(0), maxCoord), 0).rgb);\n"
    "}\n"
    "float luma(vec3 c)\n"
    "{\n"
    "    return dot(c, vec3(0.299, 0.587, 0.114));\n"
    "}\n"
    "bool eq(vec3 a, vec3 b)\n"
    "{\n"
    "    vec3 d = abs(a - b);\n"
    "    return (d.r <= uEqEps) && (d.g <= uEqEps) && (d.b <= uEqEps);\n"
    "}\n"
    "bool any_eq3(vec3 v, vec3 a, vec3 b, vec3 c)\n"
    "{\n"
    "    return eq(v, a) || eq(v, b) || eq(v, c);\n"
    "}\n"
    "bool all_eq2(vec3 v, vec3 a, vec3 b)\n"
    "{\n"
    "    return eq(v, a) && eq(v, b);\n"
    "}\n"
    "bool all_eq3(vec3 v, vec3 a, vec3 b, vec3 c)\n"
    "{\n"
    "    return eq(v, a) && eq(v, b) && eq(v, c);\n"
    "}\n"
    "bool all_eq4(vec3 v, vec3 a, vec3 b, vec3 c, vec3 d)\n"
    "{\n"
    "    return eq(v, a) && eq(v, b) && eq(v, c) && eq(v, d);\n"
    "}\n"
    "bool none_eq2(vec3 v, vec3 a, vec3 b)\n"
    "{\n"
    "    return !eq(v, a) && !eq(v, b);\n"
    "}\n"
    "bool none_eq4(vec3 v, vec3 a, vec3 b, vec3 c, vec3 d)\n"
    "{\n"
    "    return !eq(v, a) && !eq(v, b) && !eq(v, c) && !eq(v, d);\n"
    "}\n"
    "void main()\n"
    "{\n"
    "    vec2 safeSrc = max(uSrcSize, vec2(1.0));\n"
    "    vec2 safeDst = max(uDstRect.zw, vec2(1.0));\n"
    "    ivec2 maxCoord = max(ivec2(safeSrc) - ivec2(1), ivec2(0));\n"
    "    vec2 texelPos = vUV * safeSrc;\n"
    "    ivec2 c = clamp(ivec2(floor(texelPos)), ivec2(0), maxCoord);\n"
    "    vec2 sub = clamp(texelPos - vec2(c), vec2(0.0), vec2(1.0));\n"
    "    // OpenGL textures have Y=0 at bottom, so top row (A,B,C) is y+1 and bottom (G,H,I) is y-1.\n"
    "    vec3 E = fetchSrc(c, maxCoord);\n"
    "    vec3 B = fetchSrc(c + ivec2( 0,  1), maxCoord);\n"
    "    vec3 D = fetchSrc(c + ivec2(-1,  0), maxCoord);\n"
    "    vec3 F = fetchSrc(c + ivec2( 1,  0), maxCoord);\n"
    "    vec3 H = fetchSrc(c + ivec2( 0, -1), maxCoord);\n"
    "    vec3 J = E;\n"
    "    vec3 K = E;\n"
    "    vec3 L = E;\n"
    "    vec3 M = E;\n"
    "    if (!(eq(B, E) && eq(D, E) && eq(F, E) && eq(H, E)))\n"
    "    {\n"
    "        vec3 A = fetchSrc(c + ivec2(-1,  1), maxCoord);\n"
    "        vec3 C = fetchSrc(c + ivec2( 1,  1), maxCoord);\n"
    "        vec3 G = fetchSrc(c + ivec2(-1, -1), maxCoord);\n"
    "        vec3 I = fetchSrc(c + ivec2( 1, -1), maxCoord);\n"
    "        vec3 P = fetchSrc(c + ivec2( 0,  2), maxCoord);\n"
    "        vec3 Q = fetchSrc(c + ivec2(-2,  0), maxCoord);\n"
    "        vec3 R = fetchSrc(c + ivec2( 2,  0), maxCoord);\n"
    "        vec3 S = fetchSrc(c + ivec2( 0, -2), maxCoord);\n"
    "        float Bl = luma(B);\n"
    "        float Dl = luma(D);\n"
    "        float El = luma(E);\n"
    "        float Fl = luma(F);\n"
    "        float Hl = luma(H);\n"
    "        // 1:1 slope rules\n"
    "        if (eq(D, B) && !eq(D, H) && !eq(D, F))\n"
    "        {\n"
    "            if ((El >= Dl || eq(E, A)) && any_eq3(E, A, C, G) && ((El < Dl) || !eq(A, D) || !eq(E, P) || !eq(E, Q)))\n"
    "                J = D;\n"
    "        }\n"
    "        if (eq(B, F) && !eq(B, D) && !eq(B, H))\n"
    "        {\n"
    "            if ((El >= Bl || eq(E, C)) && any_eq3(E, A, C, I) && ((El < Bl) || !eq(C, B) || !eq(E, P) || !eq(E, R)))\n"
    "                K = B;\n"
    "        }\n"
    "        if (eq(H, D) && !eq(H, F) && !eq(H, B))\n"
    "        {\n"
    "            if ((El >= Hl || eq(E, G)) && any_eq3(E, A, G, I) && ((El < Hl) || !eq(G, H) || !eq(E, S) || !eq(E, Q)))\n"
    "                L = H;\n"
    "        }\n"
    "        if (eq(F, H) && !eq(F, B) && !eq(F, D))\n"
    "        {\n"
    "            if ((El >= Fl || eq(E, I)) && any_eq3(E, C, G, I) && ((El < Fl) || !eq(I, H) || !eq(E, R) || !eq(E, S)))\n"
    "                M = F;\n"
    "        }\n"
    "        // Intersection rules\n"
    "        if (!eq(E, F) && all_eq4(E, C, I, D, Q) && all_eq2(F, B, H) && !eq(F, fetchSrc(c + ivec2(3, 0), maxCoord)))\n"
    "        {\n"
    "            K = F;\n"
    "            M = F;\n"
    "        }\n"
    "        if (!eq(E, D) && all_eq4(E, A, G, F, R) && all_eq2(D, B, H) && !eq(D, fetchSrc(c + ivec2(-3, 0), maxCoord)))\n"
    "        {\n"
    "            J = D;\n"
    "            L = D;\n"
    "        }\n"
    "        if (!eq(E, H) && all_eq4(E, G, I, B, P) && all_eq2(H, D, F) && !eq(H, fetchSrc(c + ivec2(0, -3), maxCoord)))\n"
    "        {\n"
    "            L = H;\n"
    "            M = H;\n"
    "        }\n"
    "        if (!eq(E, B) && all_eq4(E, A, C, H, S) && all_eq2(B, D, F) && !eq(B, fetchSrc(c + ivec2(0, 3), maxCoord)))\n"
    "        {\n"
    "            J = B;\n"
    "            K = B;\n"
    "        }\n"
    "        if (Bl < El && all_eq4(E, G, H, I, S) && none_eq4(E, A, D, C, F))\n"
    "        {\n"
    "            J = B;\n"
    "            K = B;\n"
    "        }\n"
    "        if (Hl < El && all_eq4(E, A, B, C, P) && none_eq4(E, D, G, I, F))\n"
    "        {\n"
    "            L = H;\n"
    "            M = H;\n"
    "        }\n"
    "        if (Fl < El && all_eq4(E, A, D, G, Q) && none_eq4(E, B, C, I, H))\n"
    "        {\n"
    "            K = F;\n"
    "            M = F;\n"
    "        }\n"
    "        if (Dl < El && all_eq4(E, C, F, I, R) && none_eq4(E, B, A, G, H))\n"
    "        {\n"
    "            J = D;\n"
    "            L = D;\n"
    "        }\n"
    "        // 2:1 slope rules\n"
    "        if (!eq(H, B))\n"
    "        {\n"
    "            if (!eq(H, A) && !eq(H, E) && !eq(H, C))\n"
    "            {\n"
    "                if (all_eq3(H, G, F, R) && none_eq2(H, D, fetchSrc(c + ivec2(2, -1), maxCoord))) L = M;\n"
    "                if (all_eq3(H, I, D, Q) && none_eq2(H, F, fetchSrc(c + ivec2(-2, -1), maxCoord))) M = L;\n"
    "            }\n"
    "            if (!eq(B, I) && !eq(B, G) && !eq(B, E))\n"
    "            {\n"
    "                if (all_eq3(B, A, F, R) && none_eq2(B, D, fetchSrc(c + ivec2(2, 1), maxCoord))) J = K;\n"
    "                if (all_eq3(B, C, D, Q) && none_eq2(B, F, fetchSrc(c + ivec2(-2, 1), maxCoord))) K = J;\n"
    "            }\n"
    "        }\n"
    "        if (!eq(F, D))\n"
    "        {\n"
    "            if (!eq(D, I) && !eq(D, E) && !eq(D, C))\n"
    "            {\n"
    "                if (all_eq3(D, A, H, S) && none_eq2(D, B, fetchSrc(c + ivec2(-1, -2), maxCoord))) J = L;\n"
    "                if (all_eq3(D, G, B, P) && none_eq2(D, H, fetchSrc(c + ivec2(-1, 2), maxCoord))) L = J;\n"
    "            }\n"
    "            if (!eq(F, E) && !eq(F, A) && !eq(F, G))\n"
    "            {\n"
    "                if (all_eq3(F, C, H, S) && none_eq2(F, B, fetchSrc(c + ivec2(1, -2), maxCoord))) K = M;\n"
    "                if (all_eq3(F, I, B, P) && none_eq2(F, H, fetchSrc(c + ivec2(1, 2), maxCoord))) M = K;\n"
    "            }\n"
    "        }\n"
    "    }\n"
    "    // Sub-quadrant resolve: exact 1:1 quadrant pick at 2x Retina (where scale2x == 1.0\n"
    "    // and sub.x/y land at 0.25 / 0.75 -> blend 0.0 / 1.0), and anti-aliased\n"
    "    // sub-quadrant blend at non-integer ratios.\n"
    "    vec2 scale2x = max(safeDst / (safeSrc * 2.0), vec2(1.0));\n"
    "    vec2 blend = clamp((sub * 2.0 - vec2(1.0)) * scale2x + vec2(0.5), vec2(0.0), vec2(1.0));\n"
    "    vec3 bot = mix(L, M, blend.x);\n"
    "    vec3 top = mix(J, K, blend.x);\n"
    "    vec3 col = sanitizeRGB(mix(bot, top, blend.y));\n"
    "    xuo_fragColor = vec4(col, 1.0);\n"
    "}\n";

static GLuint hd2d_upscale_compile_shader(GLenum stage, const char *label, const char *src)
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
        fprintf(stderr, "hd2d_upscale: %s compile failed: %s\n", label, log_buf);
        glDeleteShader(shader);
        return 0;
    }

    return shader;
}

static GLuint hd2d_upscale_build_program(
    const char *label, const char *vs_body, const char *fs_body)
{
    const char *ver_line = glctx_shader_version_string();
    if (ver_line == NULL || ver_line[0] == '\0')
    {
        return 0;
    }

    char vs_src[1024];
    char fs_src[12288];
    int vs_len = snprintf(vs_src, sizeof(vs_src), "%s\n%s", ver_line, vs_body);
    int fs_len = snprintf(
        fs_src, sizeof(fs_src), "%s\n%s%s", ver_line, kFragPrecisionHeader, fs_body);
    if (vs_len <= 0 || (size_t)vs_len >= sizeof(vs_src) ||
        fs_len <= 0 || (size_t)fs_len >= sizeof(fs_src))
    {
        fprintf(stderr, "hd2d_upscale: %s shader buffer overflow\n", label);
        return 0;
    }

    GLuint vs = hd2d_upscale_compile_shader(GL_VERTEX_SHADER, label, vs_src);
    if (vs == 0)
    {
        return 0;
    }
    GLuint fs = hd2d_upscale_compile_shader(GL_FRAGMENT_SHADER, label, fs_src);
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
        fprintf(stderr, "hd2d_upscale: %s link failed: %s\n", label, log_buf);
        glDeleteProgram(prog);
        return 0;
    }

    return prog;
}

static int hd2d_upscale_validate_program(const char *label, GLuint prog, GLuint validation_vao)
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
        fprintf(stderr, "hd2d_upscale: %s validate failed: %s\n", label, log_buf);
    }

    if (rebound)
    {
        glBindVertexArray((GLuint)saved_vao);
    }
    return ok == GL_TRUE ? 1 : 0;
}

void hd2d_upscale_release_source(hd2d_upscale_t *state)
{
    if (state == NULL)
    {
        return;
    }
    if (SDL_GL_GetCurrentContext() != NULL)
    {
        if (state->src_fbo != 0)
        {
            GLuint fbo = (GLuint)state->src_fbo;
            glDeleteFramebuffers(1, &fbo);
        }
        if (state->src_tex != 0)
        {
            GLuint tex = (GLuint)state->src_tex;
            glDeleteTextures(1, &tex);
        }
    }
    state->src_fbo = 0;
    state->src_tex = 0;
    state->src_width = 0;
    state->src_height = 0;
}

int hd2d_upscale_ensure_source(hd2d_upscale_t *state, int width, int height)
{
    if (state == NULL || !state->initialized || width <= 0 || height <= 0 ||
        SDL_GL_GetCurrentContext() == NULL)
    {
        return 0;
    }
    if (state->src_fbo != 0 && state->src_tex != 0 &&
        state->src_width == width && state->src_height == height)
    {
        return 1;
    }

    GLint saved_fbo = 0;
    GLint saved_active = GL_TEXTURE0;
    GLint saved_tex = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &saved_fbo);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &saved_active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &saved_tex);

    hd2d_upscale_release_source(state);

    GLuint tex = 0;
    GLuint fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(
        GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    // GL_LINEAR is required for single-tap Sharp-Bilinear; Nearest and MMPX use texelFetch.
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);

    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)saved_fbo);
    glBindTexture(GL_TEXTURE_2D, (GLuint)saved_tex);
    glActiveTexture((GLenum)saved_active);

    if (status != GL_FRAMEBUFFER_COMPLETE)
    {
        fprintf(
            stderr,
            "hd2d_upscale: intermediate FBO (%dx%d) incomplete status=0x%04x\n",
            width,
            height,
            (unsigned int)status);
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &tex);
        return 0;
    }

    state->src_fbo = (uint32_t)fbo;
    state->src_tex = (uint32_t)tex;
    state->src_width = width;
    state->src_height = height;
    return 1;
}

int hd2d_upscale_init(hd2d_upscale_t *state)
{
    if (state == NULL)
    {
        return 0;
    }
    if (state->initialized)
    {
        return 1;
    }
    if (state->failed || SDL_GL_GetCurrentContext() == NULL)
    {
        return 0;
    }

    memset(state, 0, sizeof(*state));
    for (int i = 0; i < HD2D_UPSCALE_FILTER_COUNT; ++i)
    {
        state->u_src_size[i] = -1;
        state->u_dst_rect[i] = -1;
        state->u_eq_eps[i] = -1;
    }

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

    static const char *kLabels[HD2D_UPSCALE_FILTER_COUNT] = {
        "nearest",
        "sharp-bilinear",
        "mmpx",
    };
    const char *fs_bodies[HD2D_UPSCALE_FILTER_COUNT] = {
        kNearestFragBody,
        kSharpBilinearFragBody,
        kMmpxFragBody,
    };

    int ok = 1;
    for (int i = 0; i < HD2D_UPSCALE_FILTER_COUNT; ++i)
    {
        GLuint prog = hd2d_upscale_build_program(kLabels[i], kFullscreenVertBody, fs_bodies[i]);
        if (prog == 0)
        {
            ok = 0;
            break;
        }
        state->progs[i] = (uint32_t)prog;

        // Bind sampler to texture unit 0 once (unit 1 is reserved for Render_ArtArrayTexture).
        glUseProgram(prog);
        GLint u_src = glGetUniformLocation(prog, "uSrcTex");
        if (u_src >= 0)
        {
            glUniform1i(u_src, 0);
        }
        state->u_src_size[i] = glGetUniformLocation(prog, "uSrcSize");
        state->u_dst_rect[i] = glGetUniformLocation(prog, "uDstRect");
        state->u_eq_eps[i] = glGetUniformLocation(prog, "uEqEps");

        if (!hd2d_upscale_validate_program(kLabels[i], prog, (GLuint)state->empty_vao))
        {
            ok = 0;
            break;
        }
    }

    glUseProgram((GLuint)saved_prog);
    if (glctx_caps_get()->has_vao)
    {
        glBindVertexArray((GLuint)saved_vao);
    }

    if (!ok)
    {
        hd2d_upscale_destroy(state);
        state->failed = 1;
        return 0;
    }

    state->initialized = 1;
    return 1;
}

int hd2d_upscale_execute(
    hd2d_upscale_t *state, const hd2d_upscale_pass_t *pass, hd2d_upscale_result_t *out_result)
{
    if (out_result != NULL)
    {
        memset(out_result, 0, sizeof(*out_result));
    }
    if (state == NULL || pass == NULL || !state->initialized || pass->src_tex == 0 ||
        pass->src_width <= 0 || pass->src_height <= 0 ||
        pass->dst_width <= 0 || pass->dst_height <= 0)
    {
        return 0;
    }

    const int passthrough = hd2d_upscale_is_passthrough(
        pass->src_width, pass->src_height, pass->dst_width, pass->dst_height);
    const int filter =
        passthrough ? HD2D_UPSCALE_NEAREST : hd2d_upscale_sanitize_filter(pass->filter);
    const GLuint prog = (GLuint)state->progs[filter];
    if (prog == 0)
    {
        return 0;
    }

    // Save caller GL state completely so zero state leaks to UI/gumps/ImGui.
    GLint saved_fbo = 0;
    GLint saved_vp[4] = { 0, 0, 0, 0 };
    GLint saved_prog = 0;
    GLint saved_vao = 0;
    GLint saved_active_tex = GL_TEXTURE0;
    GLint saved_tex0 = 0;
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
    glGetBooleanv(GL_COLOR_WRITEMASK, saved_color_mask);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &saved_depth_mask);

    const GLuint target_fbo = (pass->target_fbo == HD2D_UPSCALE_TARGET_CURRENT_FBO)
                                  ? (GLuint)saved_fbo
                                  : (GLuint)pass->target_fbo;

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

    glBindFramebuffer(GL_FRAMEBUFFER, target_fbo);
    glViewport(pass->dst_x, pass->dst_y, pass->dst_width, pass->dst_height);
    glUseProgram(prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, (GLuint)pass->src_tex);

    if (state->u_src_size[filter] >= 0)
    {
        glUniform2f(state->u_src_size[filter], (float)pass->src_width, (float)pass->src_height);
    }
    if (state->u_dst_rect[filter] >= 0)
    {
        glUniform4f(
            state->u_dst_rect[filter],
            (float)pass->dst_x,
            (float)pass->dst_y,
            (float)pass->dst_width,
            (float)pass->dst_height);
    }
    if (state->u_eq_eps[filter] >= 0)
    {
        // Perceptual sRGB tolerance (~11.5/255) so MMPX diagonal edge detection fires
        // reliably across shaded UO sprites and post-tonemap lighting/haze/vignette gradients.
        glUniform1f(state->u_eq_eps[filter], 0.045f);
    }

    glDrawArrays(GL_TRIANGLES, 0, 3);

    // Restore caller GL state cleanly.
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)saved_fbo);
    glViewport(saved_vp[0], saved_vp[1], saved_vp[2], saved_vp[3]);
    glUseProgram((GLuint)saved_prog);
    if (glctx_caps_get()->has_vao)
    {
        glBindVertexArray((GLuint)saved_vao);
    }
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
        out_result->draw_calls = 1;
        out_result->passthrough = passthrough;
        out_result->filter_used = filter;
    }
    return 1;
}

void hd2d_upscale_destroy(hd2d_upscale_t *state)
{
    if (state == NULL)
    {
        return;
    }

    hd2d_upscale_release_source(state);

    if (SDL_GL_GetCurrentContext() != NULL)
    {
        for (int i = 0; i < HD2D_UPSCALE_FILTER_COUNT; ++i)
        {
            if (state->progs[i] != 0)
            {
                glDeleteProgram((GLuint)state->progs[i]);
            }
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

int hd2d_upscale_init(hd2d_upscale_t *state)
{
    (void)state;
    return 0;
}

int hd2d_upscale_ensure_source(hd2d_upscale_t *state, int width, int height)
{
    (void)state;
    (void)width;
    (void)height;
    return 0;
}

void hd2d_upscale_release_source(hd2d_upscale_t *state)
{
    if (state != NULL)
    {
        state->src_fbo = 0;
        state->src_tex = 0;
        state->src_width = 0;
        state->src_height = 0;
    }
}

int hd2d_upscale_execute(
    hd2d_upscale_t *state, const hd2d_upscale_pass_t *pass, hd2d_upscale_result_t *out_result)
{
    (void)state;
    (void)pass;
    if (out_result != NULL)
    {
        memset(out_result, 0, sizeof(*out_result));
    }
    return 0;
}

void hd2d_upscale_destroy(hd2d_upscale_t *state)
{
    if (state != NULL)
    {
        memset(state, 0, sizeof(*state));
    }
}

#endif // defined(USE_GL3) || defined(USE_GLES)
