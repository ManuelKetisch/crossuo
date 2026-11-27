// SPDX-License-Identifier: AGPL-3.0-or-later

#include "hd2d_post_tonemap.h"
#include "gfx.h"
#include "glctx.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

hd2d_tonemap_params_t hd2d_tonemap_default_params(
    int visual_preset, float ghost_strength, int has_lightmap, int bypass_bloom)
{
    hd2d_tonemap_params_t p;
    memset(&p, 0, sizeof(p));

    p.visual_preset = (visual_preset == HD2D_VISUAL_PRESET_GOTHIC_CHIAROSCURO)
                          ? HD2D_VISUAL_PRESET_GOTHIC_CHIAROSCURO
                          : HD2D_VISUAL_PRESET_DIORAMA;
    p.bloom_threshold = 1.15f;
    p.bloom_soft_knee = 0.25f;
    p.filter_radius = 1.0f;
    p.ghost_strength = ghost_strength;
    p.has_lightmap = has_lightmap ? 1 : 0;
    p.bypass_bloom = bypass_bloom ? 1 : 0;
    p.scene_is_linear = 0;

    if (p.visual_preset == HD2D_VISUAL_PRESET_GOTHIC_CHIAROSCURO)
    {
        // Diablo IV / Path of Exile 2 dark gothic chiaroscuro
        p.bloom_intensity = 0.18f;
        p.exposure = 0.78f;
        p.saturation = 0.88f;
        p.vignette = 0.22f;
    }
    else
    {
        // Octopath Traveler II / Final Fantasy Resonance HD-2D diorama
        p.bloom_intensity = 0.22f;
        p.exposure = 0.82f;
        p.saturation = 1.06f;
        p.vignette = 0.12f;
    }

    return p;
}

int hd2d_post_tonemap_compute_mips(
    int scene_width,
    int scene_height,
    int out_widths[HD2D_BLOOM_MAX_MIPS],
    int out_heights[HD2D_BLOOM_MAX_MIPS])
{
    if (scene_width <= 0 || scene_height <= 0)
    {
        return 0;
    }

    int w = scene_width / 2;
    int h = scene_height / 2;
    if (w < 1)
    {
        w = 1;
    }
    if (h < 1)
    {
        h = 1;
    }

    int count = 0;
    for (int i = 0; i < HD2D_BLOOM_MAX_MIPS; ++i)
    {
        if (out_widths != NULL)
        {
            out_widths[count] = w;
        }
        if (out_heights != NULL)
        {
            out_heights[count] = h;
        }
        ++count;

        int next_w = w / 2;
        int next_h = h / 2;
        if (next_w < 2 && next_h < 2)
        {
            break;
        }
        w = (next_w > 1) ? next_w : 1;
        h = (next_h > 1) ? next_h : 1;
    }

    return count;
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
#ifndef GL_BLEND_EQUATION_RGB
#define GL_BLEND_EQUATION_RGB 0x8009
#endif
#ifndef GL_FUNC_ADD
#define GL_FUNC_ADD 0x8006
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

// Pass 1: Lit HDR sampling + soft threshold (> 1.15 luminance) +
// Karis-averaged 13-tap Jimenez downsample across 5 overlapping sub-quads.
static const char *kPrefilterFragBody =
    "in vec2 vUV;\n"
    "out highp vec4 xuo_fragColor;\n"
    "uniform sampler2D uSceneTex;\n"
    "uniform sampler2D uLightmapTex;\n"
    "uniform vec2 uTexelSize;\n"
    "uniform vec4 uPrefilterParams;\n" // x=threshold, y=softKnee, z=hasLightmap, w=exposure
    "uniform float uSceneIsLinear;\n"
    "vec3 sanitizeHDR(vec3 c)\n"
    "{\n"
    "    c = vec3(\n"
    "        (isnan(c.r) || isinf(c.r)) ? 0.0 : c.r,\n"
    "        (isnan(c.g) || isinf(c.g)) ? 0.0 : c.g,\n"
    "        (isnan(c.b) || isinf(c.b)) ? 0.0 : c.b);\n"
    "    return clamp(max(c, vec3(0.0)), vec3(0.0), vec3(65504.0));\n"
    "}\n"
    "vec3 sampleLitHDR(vec2 uv)\n"
    "{\n"
    "    vec3 raw = sanitizeHDR(texture(uSceneTex, uv).rgb);\n"
    "    vec3 lin = (uSceneIsLinear > 0.5) ? raw : pow(min(raw, vec3(256.0)), vec3(2.2));\n"
    "    if (uPrefilterParams.z > 0.5)\n"
    "    {\n"
    "        vec3 lm = clamp(sanitizeHDR(texture(uLightmapTex, uv).rgb), vec3(0.0), vec3(64.0));\n"
    "        lin *= lm;\n"
    "    }\n"
    "    return sanitizeHDR(lin);\n"
    "}\n"
    "vec3 softThreshold(vec3 c, float threshold, float softKnee)\n"
    "{\n"
    "    float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));\n"
    "    float halfKnee = min(softKnee * 0.5, max(threshold - 1.02, 0.0));\n"
    "    float soft = clamp(luma - (threshold - halfKnee), 0.0, 2.0 * halfKnee);\n"
    "    float quad = (halfKnee > 1e-5) ? (soft * soft) / (4.0 * halfKnee) : 0.0;\n"
    "    float contrib = max(quad, luma - threshold);\n"
    "    return c * (contrib / max(luma, 1e-5));\n"
    "}\n"
    "float karisWeight(vec3 c)\n"
    "{\n"
    "    float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));\n"
    "    return 1.0 / (1.0 + max(luma, 0.0));\n"
    "}\n"
    "void main()\n"
    "{\n"
    "    vec2 d = uTexelSize;\n"
    "    float thr = uPrefilterParams.x;\n"
    "    float knee = uPrefilterParams.y;\n"
    "    vec3 a = softThreshold(sampleLitHDR(vUV + vec2(-2.0 * d.x,  2.0 * d.y)), thr, knee);\n"
    "    vec3 b = softThreshold(sampleLitHDR(vUV + vec2( 0.0,        2.0 * d.y)), thr, knee);\n"
    "    vec3 c = softThreshold(sampleLitHDR(vUV + vec2( 2.0 * d.x,  2.0 * d.y)), thr, knee);\n"
    "    vec3 d0 = softThreshold(sampleLitHDR(vUV + vec2(-2.0 * d.x, 0.0)), thr, knee);\n"
    "    vec3 e = softThreshold(sampleLitHDR(vUV), thr, knee);\n"
    "    vec3 f = softThreshold(sampleLitHDR(vUV + vec2( 2.0 * d.x,  0.0)), thr, knee);\n"
    "    vec3 g = softThreshold(sampleLitHDR(vUV + vec2(-2.0 * d.x, -2.0 * d.y)), thr, knee);\n"
    "    vec3 h = softThreshold(sampleLitHDR(vUV + vec2( 0.0,       -2.0 * d.y)), thr, knee);\n"
    "    vec3 i = softThreshold(sampleLitHDR(vUV + vec2( 2.0 * d.x, -2.0 * d.y)), thr, knee);\n"
    "    vec3 j = softThreshold(sampleLitHDR(vUV + vec2(-d.x,  d.y)), thr, knee);\n"
    "    vec3 k = softThreshold(sampleLitHDR(vUV + vec2( d.x,  d.y)), thr, knee);\n"
    "    vec3 l = softThreshold(sampleLitHDR(vUV + vec2(-d.x, -d.y)), thr, knee);\n"
    "    vec3 m = softThreshold(sampleLitHDR(vUV + vec2( d.x, -d.y)), thr, knee);\n"
    "    vec3 g0 = (j + k + l + m) * 0.25;\n"
    "    vec3 g1 = (a + b + d0 + e) * 0.25;\n"
    "    vec3 g2 = (b + c + e + f) * 0.25;\n"
    "    vec3 g3 = (d0 + e + g + h) * 0.25;\n"
    "    vec3 g4 = (e + f + h + i) * 0.25;\n"
    "    float w0 = 0.5   * karisWeight(g0);\n"
    "    float w1 = 0.125 * karisWeight(g1);\n"
    "    float w2 = 0.125 * karisWeight(g2);\n"
    "    float w3 = 0.125 * karisWeight(g3);\n"
    "    float w4 = 0.125 * karisWeight(g4);\n"
    "    vec3 outCol = (g0 * w0 + g1 * w1 + g2 * w2 + g3 * w3 + g4 * w4) /\n"
    "                  max(w0 + w1 + w2 + w3 + w4, 1e-5);\n"
    "    xuo_fragColor = vec4(sanitizeHDR(outCol), 1.0);\n"
    "}\n";

// Passes 2..N: Standard Jimenez 13-tap downsample.
static const char *kDownsampleFragBody =
    "in vec2 vUV;\n"
    "out highp vec4 xuo_fragColor;\n"
    "uniform sampler2D uSrcTex;\n"
    "uniform vec2 uTexelSize;\n"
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
    "    vec2 d = uTexelSize;\n"
    "    vec3 a = texture(uSrcTex, vUV + vec2(-2.0 * d.x,  2.0 * d.y)).rgb;\n"
    "    vec3 b = texture(uSrcTex, vUV + vec2( 0.0,        2.0 * d.y)).rgb;\n"
    "    vec3 c = texture(uSrcTex, vUV + vec2( 2.0 * d.x,  2.0 * d.y)).rgb;\n"
    "    vec3 d0 = texture(uSrcTex, vUV + vec2(-2.0 * d.x, 0.0)).rgb;\n"
    "    vec3 e = texture(uSrcTex, vUV).rgb;\n"
    "    vec3 f = texture(uSrcTex, vUV + vec2( 2.0 * d.x,  0.0)).rgb;\n"
    "    vec3 g = texture(uSrcTex, vUV + vec2(-2.0 * d.x, -2.0 * d.y)).rgb;\n"
    "    vec3 h = texture(uSrcTex, vUV + vec2( 0.0,       -2.0 * d.y)).rgb;\n"
    "    vec3 i = texture(uSrcTex, vUV + vec2( 2.0 * d.x, -2.0 * d.y)).rgb;\n"
    "    vec3 j = texture(uSrcTex, vUV + vec2(-d.x,  d.y)).rgb;\n"
    "    vec3 k = texture(uSrcTex, vUV + vec2( d.x,  d.y)).rgb;\n"
    "    vec3 l = texture(uSrcTex, vUV + vec2(-d.x, -d.y)).rgb;\n"
    "    vec3 m = texture(uSrcTex, vUV + vec2( d.x, -d.y)).rgb;\n"
    "    vec3 res = e * 0.125;\n"
    "    res += (a + c + g + i) * 0.03125;\n"
    "    res += (b + d0 + f + h) * 0.0625;\n"
    "    res += (j + k + l + m) * 0.125;\n"
    "    xuo_fragColor = vec4(sanitizeHDR(res), 1.0);\n"
    "}\n";

// Upsample Passes (bottom-up): 3x3 Tent filter with additive blending (GL_ONE, GL_ONE).
static const char *kUpsampleFragBody =
    "in vec2 vUV;\n"
    "out highp vec4 xuo_fragColor;\n"
    "uniform sampler2D uSrcTex;\n"
    "uniform vec2 uTexelSize;\n"
    "uniform float uFilterRadius;\n"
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
    "    vec2 d = uTexelSize * uFilterRadius;\n"
    "    vec3 a = texture(uSrcTex, vUV + vec2(-d.x,  d.y)).rgb;\n"
    "    vec3 b = texture(uSrcTex, vUV + vec2( 0.0,  d.y)).rgb;\n"
    "    vec3 c = texture(uSrcTex, vUV + vec2( d.x,  d.y)).rgb;\n"
    "    vec3 d0 = texture(uSrcTex, vUV + vec2(-d.x, 0.0)).rgb;\n"
    "    vec3 e = texture(uSrcTex, vUV).rgb;\n"
    "    vec3 f = texture(uSrcTex, vUV + vec2( d.x,  0.0)).rgb;\n"
    "    vec3 g = texture(uSrcTex, vUV + vec2(-d.x, -d.y)).rgb;\n"
    "    vec3 h = texture(uSrcTex, vUV + vec2( 0.0, -d.y)).rgb;\n"
    "    vec3 i = texture(uSrcTex, vUV + vec2( d.x, -d.y)).rgb;\n"
    "    vec3 tent = e * 4.0 + (b + d0 + f + h) * 2.0 + (a + c + g + i);\n"
    "    xuo_fragColor = vec4(sanitizeHDR(tent * (1.0 / 16.0)), 1.0);\n"
    "}\n";

// Final Composite Pass: HDR lightmap multiply + Bloom + ACES Filmic (Narkowicz 2015) +
// Chiaroscuro color grading (Diorama vs Gothic Chiaroscuro) + sRGB encode + Ghost tint.
static const char *kCompositeFragBody =
    "in vec2 vUV;\n"
    "out highp vec4 xuo_fragColor;\n"
    "uniform sampler2D uSceneTex;\n"
    "uniform sampler2D uLightmapTex;\n"
    "uniform sampler2D uBloomTex;\n"
    "uniform vec4 uCompositeFlags;\n" // x=hasLightmap, y=bloomIntensity, z=ghostStrength, w=sceneIsLinear
    "uniform vec4 uGradeParams;\n"    // x=exposure, y=saturation, z=vignette, w=reserved
    "uniform int uVisualPreset;\n"    // 1=HD2D_Diorama, 2=Gothic_Chiaroscuro
    "vec3 sanitizeHDR(vec3 c)\n"
    "{\n"
    "    c = vec3(\n"
    "        (isnan(c.r) || isinf(c.r)) ? 0.0 : c.r,\n"
    "        (isnan(c.g) || isinf(c.g)) ? 0.0 : c.g,\n"
    "        (isnan(c.b) || isinf(c.b)) ? 0.0 : c.b);\n"
    "    return clamp(max(c, vec3(0.0)), vec3(0.0), vec3(65504.0));\n"
    "}\n"
    "vec3 acesFilm(vec3 x)\n"
    "{\n"
    "    const float a = 2.51;\n"
    "    const float b = 0.03;\n"
    "    const float c = 2.43;\n"
    "    const float d = 0.59;\n"
    "    const float e = 0.14;\n"
    "    return clamp((x * (a * x + b)) / (x * (c * x + d) + e), 0.0, 1.0);\n"
    "}\n"
    "void main()\n"
    "{\n"
    "    vec3 raw = sanitizeHDR(texture(uSceneTex, vUV).rgb);\n"
    "    vec3 linearLit = (uCompositeFlags.w > 0.5) ? raw : pow(min(raw, vec3(256.0)), vec3(2.2));\n"
    "    if (uCompositeFlags.x > 0.5)\n"
    "    {\n"
    "        vec3 lm = clamp(sanitizeHDR(texture(uLightmapTex, vUV).rgb), vec3(0.0), vec3(64.0));\n"
    "        linearLit *= lm;\n"
    "    }\n"
    "    vec3 hdr = linearLit;\n"
    "    if (uCompositeFlags.y > 0.0001)\n"
    "    {\n"
    "        vec3 bloom = sanitizeHDR(texture(uBloomTex, vUV).rgb);\n"
    "        hdr += bloom * uCompositeFlags.y;\n"
    "    }\n"
    "    vec3 mapped = acesFilm(hdr * uGradeParams.x);\n"
    "    vec3 graded = mapped;\n"
    "    if (uVisualPreset == 2)\n"
    "    {\n"
    "        // Gothic_Chiaroscuro (Diablo IV / PoE2): deep obsidian/slate shadows,\n"
    "        // legible dungeon darks, desaturated midtones (~0.88), warm ember highlights.\n"
    "        float mappedLuma = dot(mapped, vec3(0.2126, 0.7152, 0.0722));\n"
    "        float midShadowWeight = smoothstep(0.02, 0.22, mappedLuma)\n"
    "                              * (1.0 - smoothstep(0.25, 0.65, mappedLuma));\n"
    "        vec3 curved = mix(mapped, pow(max(mapped, vec3(0.0)), vec3(1.06)), midShadowWeight);\n"
    "        float luma = dot(curved, vec3(0.2126, 0.7152, 0.0722));\n"
    "        float hiMask = smoothstep(0.35, 0.94, luma);\n"
    "        float shMask = 1.0 - smoothstep(0.0, 0.42, luma);\n"
    "        float sat = mix(uGradeParams.y, 1.02, hiMask * 0.65);\n"
    "        graded = mix(vec3(luma), curved, sat);\n"
    "        vec3 shadowTint = mix(vec3(1.0), vec3(0.93, 0.96, 1.05), shMask);\n"
    "        vec3 highlightTint = mix(vec3(1.0), vec3(1.07, 0.97, 0.89), hiMask);\n"
    "        graded *= shadowTint * highlightTint;\n"
    "    }\n"
    "    else\n"
    "    {\n"
    "        // HD2D_Diorama (Octopath Traveler II / Final Fantasy Resonance):\n"
    "        // warm sunlit amber highlights, subtle cool indigo shadow lift, crisp saturation.\n"
    "        float luma = dot(mapped, vec3(0.2126, 0.7152, 0.0722));\n"
    "        graded = mix(vec3(luma), mapped, uGradeParams.y);\n"
    "        float hiMask = smoothstep(0.30, 0.92, luma);\n"
    "        float shMask = smoothstep(0.002, 0.03, luma) * (1.0 - smoothstep(0.05, 0.35, luma));\n"
    "        vec3 warmGain = mix(vec3(1.0), vec3(1.06, 1.01, 0.93), hiMask);\n"
    "        graded = graded * warmGain + vec3(0.003, 0.005, 0.012) * shMask;\n"
    "    }\n"
    "    vec2 centered = vUV * 2.0 - 1.0;\n"
    "    float vig = 1.0 - clamp(dot(centered, centered) * 0.5, 0.0, 1.0) * uGradeParams.z;\n"
    "    graded = clamp(graded * vig, 0.0, 1.0);\n"
    "    vec3 srgbOut = pow(graded, vec3(1.0 / 2.2));\n"
    "    if (uCompositeFlags.z > 0.001)\n"
    "    {\n"
    "        float gluma = dot(srgbOut, vec3(0.2126, 0.7152, 0.0722));\n"
    "        vec3 ghost = vec3(gluma) * vec3(0.86, 0.90, 0.96);\n"
    "        srgbOut = mix(srgbOut, ghost, clamp(uCompositeFlags.z, 0.0, 1.0));\n"
    "    }\n"
    "    xuo_fragColor = vec4(clamp(srgbOut, 0.0, 1.0), 1.0);\n"
    "}\n";

static GLuint hd2d_compile_shader(GLenum stage, const char *label, const char *src)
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
        fprintf(stderr, "hd2d_post_tonemap: %s compile failed: %s\n", label, log_buf);
        glDeleteShader(shader);
        return 0;
    }

    return shader;
}

static GLuint hd2d_build_program(
    const char *label, const char *vs_body, const char *fs_body, GLuint validation_vao)
{
    const char *ver_line = glctx_shader_version_string();
    if (ver_line == NULL || ver_line[0] == '\0')
    {
        return 0;
    }

    char vs_src[1024];
    char fs_src[8192];
    int vs_len = snprintf(vs_src, sizeof(vs_src), "%s\n%s", ver_line, vs_body);
    int fs_len = snprintf(
        fs_src, sizeof(fs_src), "%s\n%s%s", ver_line, kFragPrecisionHeader, fs_body);
    if (vs_len <= 0 || (size_t)vs_len >= sizeof(vs_src) ||
        fs_len <= 0 || (size_t)fs_len >= sizeof(fs_src))
    {
        fprintf(stderr, "hd2d_post_tonemap: %s shader buffer overflow\n", label);
        return 0;
    }

    GLuint vs = hd2d_compile_shader(GL_VERTEX_SHADER, label, vs_src);
    if (vs == 0)
    {
        return 0;
    }
    GLuint fs = hd2d_compile_shader(GL_FRAGMENT_SHADER, label, fs_src);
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
        fprintf(stderr, "hd2d_post_tonemap: %s link failed: %s\n", label, log_buf);
        glDeleteProgram(prog);
        return 0;
    }

    (void)validation_vao;
    return prog;
}

static int hd2d_validate_program(const char *label, GLuint prog, GLuint validation_vao)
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
        fprintf(stderr, "hd2d_post_tonemap: %s validate failed: %s\n", label, log_buf);
    }

    if (rebound)
    {
        glBindVertexArray((GLuint)saved_vao);
    }
    return ok == GL_TRUE ? 1 : 0;
}

static void hd2d_destroy_bloom_pyramid(hd2d_post_tonemap_t *state)
{
    if (state == NULL)
    {
        return;
    }

    if (SDL_GL_GetCurrentContext() != NULL)
    {
        for (int i = 0; i < HD2D_BLOOM_MAX_MIPS; ++i)
        {
            if (state->mip_fbos[i] != 0)
            {
                GLuint fbo = (GLuint)state->mip_fbos[i];
                glDeleteFramebuffers(1, &fbo);
            }
            if (state->mip_texs[i] != 0)
            {
                GLuint tex = (GLuint)state->mip_texs[i];
                glDeleteTextures(1, &tex);
            }
        }
    }

    memset(state->mip_fbos, 0, sizeof(state->mip_fbos));
    memset(state->mip_texs, 0, sizeof(state->mip_texs));
    memset(state->mip_widths, 0, sizeof(state->mip_widths));
    memset(state->mip_heights, 0, sizeof(state->mip_heights));
    state->mip_count = 0;
    state->scene_width = 0;
    state->scene_height = 0;
}

static int hd2d_allocate_bloom_pyramid(hd2d_post_tonemap_t *state, int scene_width, int scene_height)
{
    int widths[HD2D_BLOOM_MAX_MIPS];
    int heights[HD2D_BLOOM_MAX_MIPS];
    int count = hd2d_post_tonemap_compute_mips(scene_width, scene_height, widths, heights);
    if (count <= 0)
    {
        return 0;
    }

    GLint saved_fbo = 0;
    GLint saved_active = GL_TEXTURE0;
    GLint saved_tex = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &saved_fbo);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &saved_active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &saved_tex);

    hd2d_destroy_bloom_pyramid(state);

    int ok = 1;
    for (int i = 0; i < count; ++i)
    {
        GLuint tex = 0;
        GLuint fbo = 0;
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(
            GL_TEXTURE_2D,
            0,
            GL_RGBA16F,
            widths[i],
            heights[i],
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
        state->mip_texs[i] = (uint32_t)tex;
        state->mip_fbos[i] = (uint32_t)fbo;
        state->mip_widths[i] = widths[i];
        state->mip_heights[i] = heights[i];

        if (status != GL_FRAMEBUFFER_COMPLETE)
        {
            fprintf(
                stderr,
                "hd2d_post_tonemap: bloom mip %d (%dx%d) incomplete FBO status=0x%04x\n",
                i,
                widths[i],
                heights[i],
                (unsigned int)status);
            ok = 0;
            break;
        }
    }

    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)saved_fbo);
    glBindTexture(GL_TEXTURE_2D, (GLuint)saved_tex);
    glActiveTexture((GLenum)saved_active);

    if (!ok)
    {
        hd2d_destroy_bloom_pyramid(state);
        return 0;
    }

    state->mip_count = count;
    state->scene_width = scene_width;
    state->scene_height = scene_height;
    return 1;
}

int hd2d_post_tonemap_init(hd2d_post_tonemap_t *state, int scene_width, int scene_height)
{
    if (state == NULL)
    {
        return 0;
    }
    if (state->initialized)
    {
        return hd2d_post_tonemap_resize(state, scene_width, scene_height);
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

    state->prog_prefilter = (uint32_t)hd2d_build_program(
        "prefilter", kFullscreenVertBody, kPrefilterFragBody, (GLuint)state->empty_vao);
    state->prog_downsample = (uint32_t)hd2d_build_program(
        "downsample", kFullscreenVertBody, kDownsampleFragBody, (GLuint)state->empty_vao);
    state->prog_upsample = (uint32_t)hd2d_build_program(
        "upsample", kFullscreenVertBody, kUpsampleFragBody, (GLuint)state->empty_vao);
    state->prog_composite = (uint32_t)hd2d_build_program(
        "composite", kFullscreenVertBody, kCompositeFragBody, (GLuint)state->empty_vao);

    if (state->prog_prefilter == 0 || state->prog_downsample == 0 ||
        state->prog_upsample == 0 || state->prog_composite == 0)
    {
        hd2d_post_tonemap_destroy(state);
        state->failed = 1;
        glUseProgram((GLuint)saved_prog);
        if (glctx_caps_get()->has_vao)
        {
            glBindVertexArray((GLuint)saved_vao);
        }
        return 0;
    }

    // Assign sampler texture units once (unit 1 is NEVER used; reserved for Render_ArtArrayTexture).
    glUseProgram((GLuint)state->prog_prefilter);
    {
        GLint u_scene = glGetUniformLocation((GLuint)state->prog_prefilter, "uSceneTex");
        GLint u_lm = glGetUniformLocation((GLuint)state->prog_prefilter, "uLightmapTex");
        if (u_scene >= 0) glUniform1i(u_scene, 0);
        if (u_lm >= 0) glUniform1i(u_lm, 2);
        state->u_prefilter_texel_size =
            glGetUniformLocation((GLuint)state->prog_prefilter, "uTexelSize");
        state->u_prefilter_params =
            glGetUniformLocation((GLuint)state->prog_prefilter, "uPrefilterParams");
        state->u_prefilter_scene_linear =
            glGetUniformLocation((GLuint)state->prog_prefilter, "uSceneIsLinear");
    }

    glUseProgram((GLuint)state->prog_downsample);
    {
        GLint u_src = glGetUniformLocation((GLuint)state->prog_downsample, "uSrcTex");
        if (u_src >= 0) glUniform1i(u_src, 0);
        state->u_downsample_texel_size =
            glGetUniformLocation((GLuint)state->prog_downsample, "uTexelSize");
    }

    glUseProgram((GLuint)state->prog_upsample);
    {
        GLint u_src = glGetUniformLocation((GLuint)state->prog_upsample, "uSrcTex");
        if (u_src >= 0) glUniform1i(u_src, 0);
        state->u_upsample_texel_size =
            glGetUniformLocation((GLuint)state->prog_upsample, "uTexelSize");
        state->u_upsample_filter_radius =
            glGetUniformLocation((GLuint)state->prog_upsample, "uFilterRadius");
    }

    glUseProgram((GLuint)state->prog_composite);
    {
        GLint u_scene = glGetUniformLocation((GLuint)state->prog_composite, "uSceneTex");
        GLint u_lm = glGetUniformLocation((GLuint)state->prog_composite, "uLightmapTex");
        GLint u_bloom = glGetUniformLocation((GLuint)state->prog_composite, "uBloomTex");
        if (u_scene >= 0) glUniform1i(u_scene, 0);
        if (u_lm >= 0) glUniform1i(u_lm, 2);
        if (u_bloom >= 0) glUniform1i(u_bloom, 3);
        state->u_composite_flags =
            glGetUniformLocation((GLuint)state->prog_composite, "uCompositeFlags");
        state->u_composite_grade =
            glGetUniformLocation((GLuint)state->prog_composite, "uGradeParams");
        state->u_composite_preset =
            glGetUniformLocation((GLuint)state->prog_composite, "uVisualPreset");
    }

    int valid = 1;
    valid = valid && hd2d_validate_program("prefilter", (GLuint)state->prog_prefilter, (GLuint)state->empty_vao);
    valid = valid && hd2d_validate_program("downsample", (GLuint)state->prog_downsample, (GLuint)state->empty_vao);
    valid = valid && hd2d_validate_program("upsample", (GLuint)state->prog_upsample, (GLuint)state->empty_vao);
    valid = valid && hd2d_validate_program("composite", (GLuint)state->prog_composite, (GLuint)state->empty_vao);

    glUseProgram((GLuint)saved_prog);
    if (glctx_caps_get()->has_vao)
    {
        glBindVertexArray((GLuint)saved_vao);
    }

    if (!valid)
    {
        hd2d_post_tonemap_destroy(state);
        state->failed = 1;
        return 0;
    }

    state->initialized = 1;

    if (scene_width > 0 && scene_height > 0)
    {
        if (!hd2d_allocate_bloom_pyramid(state, scene_width, scene_height))
        {
            hd2d_post_tonemap_destroy(state);
            state->failed = 1;
            return 0;
        }
    }

    return 1;
}

int hd2d_post_tonemap_resize(hd2d_post_tonemap_t *state, int scene_width, int scene_height)
{
    if (state == NULL || !state->initialized || scene_width <= 0 || scene_height <= 0)
    {
        return 0;
    }
    if (state->scene_width == scene_width && state->scene_height == scene_height &&
        state->mip_count > 0)
    {
        return 1;
    }
    return hd2d_allocate_bloom_pyramid(state, scene_width, scene_height);
}

int hd2d_post_tonemap_execute(hd2d_post_tonemap_t *state, const hd2d_tonemap_pass_t *pass)
{
    if (state == NULL || pass == NULL || !state->initialized || pass->scene_tex == 0 ||
        pass->scene_width <= 0 || pass->scene_height <= 0 ||
        pass->dst_width <= 0 || pass->dst_height <= 0)
    {
        return 0;
    }

    if (state->scene_width != pass->scene_width || state->scene_height != pass->scene_height ||
        state->mip_count <= 0)
    {
        if (!hd2d_post_tonemap_resize(state, pass->scene_width, pass->scene_height))
        {
            return 0;
        }
    }

    // Save caller GL state cleanly so zero state leaks to World UI or ImGui.
    GLint saved_fbo = 0;
    GLint saved_vp[4] = { 0, 0, 0, 0 };
    GLint saved_prog = 0;
    GLint saved_vao = 0;
    GLint saved_active_tex = GL_TEXTURE0;
    GLint saved_tex0 = 0;
    GLint saved_tex2 = 0;
    GLint saved_tex3 = 0;
    GLboolean saved_depth = glIsEnabled(GL_DEPTH_TEST);
    GLboolean saved_stencil = glIsEnabled(GL_STENCIL_TEST);
    GLboolean saved_blend = glIsEnabled(GL_BLEND);
    GLboolean saved_scissor = glIsEnabled(GL_SCISSOR_TEST);
    GLboolean saved_color_mask[4] = { GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
    GLboolean saved_depth_mask = GL_TRUE;
    GLint saved_blend_src = GL_ONE;
    GLint saved_blend_dst = GL_ZERO;
    GLint saved_blend_eq = GL_FUNC_ADD;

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
    glActiveTexture(GL_TEXTURE3);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &saved_tex3);
    glGetBooleanv(GL_COLOR_WRITEMASK, saved_color_mask);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &saved_depth_mask);
    glGetIntegerv(GL_BLEND_SRC_RGB, &saved_blend_src);
    glGetIntegerv(GL_BLEND_DST_RGB, &saved_blend_dst);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &saved_blend_eq);

    const GLuint target_fbo = (pass->target_fbo == HD2D_POST_TARGET_CURRENT_FBO)
                                  ? (GLuint)saved_fbo
                                  : (GLuint)pass->target_fbo;
    const GLuint fallback_tex =
        (pass->fallback_white_tex != 0) ? (GLuint)pass->fallback_white_tex : (GLuint)pass->scene_tex;
    const int has_lm = (pass->params.has_lightmap && pass->lightmap_tex != 0) ? 1 : 0;
    const GLuint lm_tex = has_lm ? (GLuint)pass->lightmap_tex : fallback_tex;
    const int run_bloom =
        (!pass->params.bypass_bloom && pass->params.bloom_intensity > 0.0001f && state->mip_count > 0)
            ? 1
            : 0;

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_FALSE);

    if (glctx_caps_get()->has_vao && state->empty_vao != 0)
    {
        glBindVertexArray((GLuint)state->empty_vao);
    }

    int draw_calls = 0;

    if (run_bloom)
    {
        // Pass 1: Prefilter + Karis-averaged 13-tap downsample (lit HDR -> mip 0)
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)state->mip_fbos[0]);
        glViewport(0, 0, state->mip_widths[0], state->mip_heights[0]);
        glUseProgram((GLuint)state->prog_prefilter);

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, (GLuint)pass->scene_tex);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, lm_tex);

        if (state->u_prefilter_texel_size >= 0)
        {
            glUniform2f(
                state->u_prefilter_texel_size,
                1.0f / (float)pass->scene_width,
                1.0f / (float)pass->scene_height);
        }
        if (state->u_prefilter_params >= 0)
        {
            glUniform4f(
                state->u_prefilter_params,
                pass->params.bloom_threshold,
                pass->params.bloom_soft_knee,
                has_lm ? 1.0f : 0.0f,
                pass->params.exposure);
        }
        if (state->u_prefilter_scene_linear >= 0)
        {
            glUniform1f(state->u_prefilter_scene_linear, pass->params.scene_is_linear ? 1.0f : 0.0f);
        }

        glDrawArrays(GL_TRIANGLES, 0, 3);
        ++draw_calls;

        // Passes 2..N: Jimenez 13-tap downsample down the bloom pyramid
        if (state->mip_count > 1)
        {
            glUseProgram((GLuint)state->prog_downsample);
            glActiveTexture(GL_TEXTURE0);
            for (int i = 1; i < state->mip_count; ++i)
            {
                glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)state->mip_fbos[i]);
                glViewport(0, 0, state->mip_widths[i], state->mip_heights[i]);
                glBindTexture(GL_TEXTURE_2D, (GLuint)state->mip_texs[i - 1]);
                if (state->u_downsample_texel_size >= 0)
                {
                    glUniform2f(
                        state->u_downsample_texel_size,
                        1.0f / (float)state->mip_widths[i - 1],
                        1.0f / (float)state->mip_heights[i - 1]);
                }
                glDrawArrays(GL_TRIANGLES, 0, 3);
                ++draw_calls;
            }

            // Upsample Passes (bottom-up): 3x3 Tent filter with additive blending
            glEnable(GL_BLEND);
            glBlendEquation(GL_FUNC_ADD);
            glBlendFunc(GL_ONE, GL_ONE);
            glUseProgram((GLuint)state->prog_upsample);
            if (state->u_upsample_filter_radius >= 0)
            {
                glUniform1f(state->u_upsample_filter_radius, pass->params.filter_radius);
            }

            for (int i = state->mip_count - 1; i > 0; --i)
            {
                glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)state->mip_fbos[i - 1]);
                glViewport(0, 0, state->mip_widths[i - 1], state->mip_heights[i - 1]);
                glBindTexture(GL_TEXTURE_2D, (GLuint)state->mip_texs[i]);
                if (state->u_upsample_texel_size >= 0)
                {
                    glUniform2f(
                        state->u_upsample_texel_size,
                        1.0f / (float)state->mip_widths[i],
                        1.0f / (float)state->mip_heights[i]);
                }
                glDrawArrays(GL_TRIANGLES, 0, 3);
                ++draw_calls;
            }
            glDisable(GL_BLEND);
        }
    }

    // Final Composite Pass: HDR lightmap + Bloom + ACES Filmic + Chiaroscuro + Ghost Tint
    glBindFramebuffer(GL_FRAMEBUFFER, target_fbo);
    glViewport(pass->dst_x, pass->dst_y, pass->dst_width, pass->dst_height);
    glUseProgram((GLuint)state->prog_composite);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, (GLuint)pass->scene_tex);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, lm_tex);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(
        GL_TEXTURE_2D,
        run_bloom ? (GLuint)state->mip_texs[0] : fallback_tex);

    if (state->u_composite_flags >= 0)
    {
        glUniform4f(
            state->u_composite_flags,
            has_lm ? 1.0f : 0.0f,
            run_bloom ? pass->params.bloom_intensity : 0.0f,
            pass->params.ghost_strength,
            pass->params.scene_is_linear ? 1.0f : 0.0f);
    }
    if (state->u_composite_grade >= 0)
    {
        glUniform4f(
            state->u_composite_grade,
            pass->params.exposure,
            pass->params.saturation,
            pass->params.vignette,
            0.0f);
    }
    if (state->u_composite_preset >= 0)
    {
        glUniform1i(state->u_composite_preset, pass->params.visual_preset);
    }

    glDrawArrays(GL_TRIANGLES, 0, 3);
    ++draw_calls;

    // Restore caller GL state completely.
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)saved_fbo);
    glViewport(saved_vp[0], saved_vp[1], saved_vp[2], saved_vp[3]);
    glUseProgram((GLuint)saved_prog);
    if (glctx_caps_get()->has_vao)
    {
        glBindVertexArray((GLuint)saved_vao);
    }

    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, (GLuint)saved_tex3);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, (GLuint)saved_tex2);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, (GLuint)saved_tex0);
    glActiveTexture((GLenum)saved_active_tex);

    glColorMask(
        saved_color_mask[0], saved_color_mask[1], saved_color_mask[2], saved_color_mask[3]);
    glDepthMask(saved_depth_mask);
    glBlendEquation((GLenum)saved_blend_eq);
    glBlendFunc((GLenum)saved_blend_src, (GLenum)saved_blend_dst);

    if (saved_blend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    if (saved_depth) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (saved_stencil) glEnable(GL_STENCIL_TEST); else glDisable(GL_STENCIL_TEST);
    if (saved_scissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);

    return draw_calls;
}

void hd2d_post_tonemap_destroy(hd2d_post_tonemap_t *state)
{
    if (state == NULL)
    {
        return;
    }

    hd2d_destroy_bloom_pyramid(state);

    if (SDL_GL_GetCurrentContext() != NULL)
    {
        if (state->prog_prefilter != 0)
        {
            glDeleteProgram((GLuint)state->prog_prefilter);
        }
        if (state->prog_downsample != 0)
        {
            glDeleteProgram((GLuint)state->prog_downsample);
        }
        if (state->prog_upsample != 0)
        {
            glDeleteProgram((GLuint)state->prog_upsample);
        }
        if (state->prog_composite != 0)
        {
            glDeleteProgram((GLuint)state->prog_composite);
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

int hd2d_post_tonemap_init(hd2d_post_tonemap_t *state, int scene_width, int scene_height)
{
    (void)state;
    (void)scene_width;
    (void)scene_height;
    return 0;
}

int hd2d_post_tonemap_resize(hd2d_post_tonemap_t *state, int scene_width, int scene_height)
{
    (void)state;
    (void)scene_width;
    (void)scene_height;
    return 0;
}

int hd2d_post_tonemap_execute(hd2d_post_tonemap_t *state, const hd2d_tonemap_pass_t *pass)
{
    (void)state;
    (void)pass;
    return 0;
}

void hd2d_post_tonemap_destroy(hd2d_post_tonemap_t *state)
{
    if (state != NULL)
    {
        memset(state, 0, sizeof(*state));
    }
}

#endif // defined(USE_GL3) || defined(USE_GLES)
