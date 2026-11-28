// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Danny Angelo Carminati Grein

#include "shaderbuilder.h"
#include "glctx.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The triangle the renderer draws with is the same everywhere; what changes
// with the context flavour is the version line, the attribute/varying
// qualifiers and (on ES) the sampler precision plus the legacy texture2D()
// spelling. Assembling the source here keeps one copy of the shader logic for
// every backend instead of one frozen per build.

static const char *s_vertex = NULL;
static const char *s_fragment = NULL;
static const char *s_fragment_hd_material = NULL;

// attributes are declared in a fixed order: inPos, inUV, inColor, inNormal,
// inLayer (locations 0..4), which the vertex layout depends on
static const char *s_attributes[] = {
    "vec3 inPos;",
    "vec2 inUV;",
    "vec4 inColor;",
    "vec3 inNormal;",
    "float inLayer;",
};

static const char *VERTEX_BODY =
    "    vUV = inUV;\n"
    "    vColor = inColor;\n"
    "    vNormal = inNormal;\n"
    "    vLayer = inLayer;\n"
    "    gl_Position = uProjectionView * uModel * vec4(inPos, 1.0);\n";

static const char *FRAGMENT_BODY_PREFIX =
    "    vec4 textureColor = sampleTex(vUV, vLayer);\n"
    "    if (uAlphaTestEnabled != 0 && textureColor.a <= uAlphaRef) {\n"
    "        discard;\n"
    "    }\n"
    "    \n"
    "    int baseMode = drawMode;\n"
    "    float checkTrans = 0.0;\n"
    "    if (drawMode >= 100) {\n"
    "        checkTrans = 1.0;\n"
    "        baseMode = drawMode - 100;\n"
    "    }\n"
    "    if (textureColor.a != 0.0)\n"
    "    {\n"
    "        // SDM_LAND = 6 or SDM_LAND_COLORED = 7: apply lighting\n"
    "        if (baseMode == 6 || baseMode == 7)\n"
    "        {\n"
    "            float sunLen = length(uSunDir);\n"
    "            vec3 lightDir = (sunLen > 0.0001) ? (uSunDir / sunLen) : normalize(vec3(-1.0, -1.0, 0.5));\n"
    "            vec3 normal = normalize(vNormal);\n"
    "            // Normalize flat-ground (0,0,1) response to UO's classic baseline (1/3 + 0.5)\n"
    "            // so stretched SDM_LAND tiles match adjacent flat DrawLandArt tiles seamlessly.\n"
    "            float light = max(dot(normal, lightDir) + (0.83333334 - lightDir.z), 0.0);\n"
    "            \n"
    "            if (baseMode == 7) // SDM_LAND_COLORED\n"
    "            {\n"
    "                int index = int(textureColor.r * 31.875) * 3;\n"
    "                xuo_fragColor = (vec4(colors[index], colors[index + 1], colors[index + 2], textureColor.a) * vColor) * light;\n"
    "            }\n"
    "            else // SDM_LAND\n"
    "            {\n"
    "                xuo_fragColor = (textureColor * vColor) * light;\n"
    "            }\n"
    "        }\n"
    "        // SDM_COLORED = 1 || SDM_PARTIAL_HUE = 2\n"
    "        else if (baseMode == 1 || (baseMode == 2 && textureColor.r == textureColor.g && textureColor.r == textureColor.b))\n"
    "        {\n"
    "            int index = int(textureColor.r * 31.875) * 3;\n"
    "            xuo_fragColor = vec4(colors[index], colors[index + 1], colors[index + 2], textureColor.a) * vColor;\n"
    "        }\n"
    "        // SDM_TEXT_COLORED = 4 || SDM_TEXT_COLORED_NO_BLACK = 3\n"
    "        else if (baseMode == 4 || (baseMode == 3 && textureColor.r > 0.04))\n"
    "        {\n"
    "            xuo_fragColor = vec4(colors[90], colors[91], colors[92], textureColor.a) * vColor;\n"
    "        }\n"
    "        // SDM_SPECTRAL = 10, SDM_SPECIAL_SPECTRAL = 11, SDM_SHADOW = 12\n"
    "        else if (baseMode > 9)\n"
    "        {\n"
    "            float red = textureColor.r;\n"
    "            if (baseMode > 10)\n"
    "            {\n"
    "                if (baseMode > 11)\n"
    "                    red = 0.6;\n"
    "                else\n"
    "                    red *= 0.5;\n"
    "            }\n"
    "            else\n"
    "                red *= 1.5;\n"
    "            xuo_fragColor = vec4(red, red, red, textureColor.a) * vColor;\n"
    "        }\n"
    "        else\n"
    "        {\n"
    "            xuo_fragColor = textureColor * vColor;\n"
    "        }\n"
    "    }\n"
    "    else\n"
    "    {\n"
    "        xuo_fragColor = textureColor * vColor;\n"
    "    }\n";

static const char *FRAGMENT_BODY_HD_MATERIAL =
    "    if ((uMaterialParams.x > 0.5 || uMaterialParams.y > 0.5) && textureColor.a > 0.05 && baseMode < 10)\n"
    "    {\n"
    "        float hasN = uMaterialParams.x;\n"
    "        float hasE = uMaterialParams.y;\n"
    "        float isDxt5nm = uMaterialParams.z;\n"
    "        bool sample2D = (vLayer < 0.0 || uMaterialParams.w > 0.5);\n"
    "        vec3 mapN = vec3(0.0, 0.0, 1.0);\n"
    "        if (hasN > 0.5)\n"
    "        {\n"
    "            vec4 rawN = sample2D ? texture(uNormalTex, vUV) : texture(uNormalArray, vec3(vUV, vLayer));\n"
    "            mapN = decodeNormalSample(rawN, isDxt5nm);\n"
    "            float uvDxN = dFdx(vUV.x);\n"
    "            float flipXN = (abs(uvDxN) > 1e-6) ? sign(uvDxN) : 1.0;\n"
    "            mapN.x *= flipXN;\n"
    "        }\n"
    "        vec4 rawE = vec4(0.0, 0.0, 0.0, 1.0);\n"
    "        if (hasE > 0.5)\n"
    "        {\n"
    "            rawE = sample2D ? texture(uEmissiveTex, vUV) : texture(uEmissiveArray, vec3(vUV, vLayer));\n"
    "        }\n"
    "        float sLenN = length(uSunDir);\n"
    "        vec3 sunBase = (sLenN > 0.0001) ? (uSunDir / sLenN) : normalize(vec3(-1.0, -1.0, 0.5));\n"
    "        vec3 sunL = normalize(vec3(sunBase.x, sunBase.y, max(sunBase.z, 0.35)));\n"
    "        float sunNdotL = max(dot(mapN, sunL), 0.0);\n"
    "        float sunRatio = clamp(sunNdotL / max(sunL.z, 0.25), 0.35, 1.55);\n"
    "        float domW = clamp(uDomLightDir.w, 0.0, 0.90);\n"
    "        vec3 domL = sunL;\n"
    "        float diffuseFactor = sunRatio;\n"
    "        if (domW > 0.001)\n"
    "        {\n"
    "            domL = normalize(vec3(uDomLightDir.x, uDomLightDir.y, max(uDomLightDir.z, 0.35)));\n"
    "            float domNdotL = max(dot(mapN, domL), 0.0);\n"
    "            float domRatio = clamp(domNdotL / max(domL.z, 0.25), 0.35, 1.75);\n"
    "            diffuseFactor = mix(sunRatio, domRatio, clamp(domW, 0.0, 0.85));\n"
    "        }\n"
    "        float roughness = clamp(rawE.a, 0.08, 1.0);\n"
    "        float smoothness = 1.0 - roughness;\n"
    "        vec3 specTerm = vec3(0.0);\n"
    "        if (smoothness > 0.001)\n"
    "        {\n"
    "            vec3 specL = (domW > 0.05) ? normalize(mix(sunL, domL, domW)) : sunL;\n"
    "            vec3 halfV = normalize(specL + vec3(0.0, 0.0, 1.0));\n"
    "            float ndoth = max(dot(mapN, halfV), 0.0);\n"
    "            float specPow = mix(8.0, 96.0, smoothness * smoothness);\n"
    "            float specGain = smoothness * smoothness * 0.65 * max(uDomLightColor.a, 0.5);\n"
    "            vec3 specCol = mix(vec3(1.0, 0.96, 0.90), uDomLightColor.rgb, clamp(domW, 0.0, 0.85));\n"
    "            specTerm = specCol * (pow(ndoth, specPow) * specGain);\n"
    "        }\n"
    "        vec3 emisClean = max(rawE.rgb - vec3(0.015), vec3(0.0)) / 0.985;\n"
    "        vec3 emisTerm = min(emisClean * 2.25, vec3(16.0));\n"
    "        xuo_fragColor.rgb = min(xuo_fragColor.rgb * diffuseFactor + specTerm + emisTerm, vec3(16.0));\n"
    "    }\n";

static const char *FRAGMENT_BODY_SUFFIX =
    "    if (uRimLight.a > 0.001 && (baseMode == 0 || baseMode == 1 || baseMode == 2) && textureColor.a > 0.5)\n"
    "    {\n"
    "        vec2 texSize = (vLayer >= 0.0) ? vec2(textureSize(uTexArray, 0).xy) : vec2(textureSize(uTex, 0));\n"
    "        vec2 texel = 1.0 / max(texSize, vec2(1.0));\n"
    "        float uvDx = dFdx(vUV.x);\n"
    "        float flipX = (abs(uvDx) > 1e-6) ? sign(uvDx) : 1.0;\n"
    "        vec2 sun2d = vec2(uSunDir.x * flipX, -uSunDir.z);\n"
    "        float sLen = length(sun2d);\n"
    "        vec2 rimStep = ((sLen > 0.001) ? (sun2d / sLen) : vec2(-0.7071, -0.7071)) * texel;\n"
    "        vec2 uv1 = vUV + rimStep;\n"
    "        vec2 uv2 = vUV + vec2(0.0, -texel.y);\n"
    "        float a1 = (uv1.x >= 0.0 && uv1.x <= 1.0 && uv1.y >= 0.0 && uv1.y <= 1.0)\n"
    "            ? sampleTex(uv1, vLayer).a : 0.0;\n"
    "        float a2 = (uv2.x >= 0.0 && uv2.x <= 1.0 && uv2.y >= 0.0 && uv2.y <= 1.0)\n"
    "            ? sampleTex(uv2, vLayer).a : 0.0;\n"
    "        float edge = clamp((1.0 - a1) * 0.70 + (1.0 - a2) * 0.30, 0.0, 1.0);\n"
    "        float rimLum = dot(xuo_fragColor.rgb, vec3(0.299, 0.587, 0.114));\n"
    "        float rimFactor = edge * uRimLight.a * (0.55 + 0.45 * clamp(rimLum, 0.0, 1.0));\n"
    "        xuo_fragColor.rgb += uRimLight.rgb * rimFactor;\n"
    "    }\n"
    "    if (checkTrans > 0.0)\n"
    "    {\n"
    "        // fc = the fragment position in active-target pixels relative to the\n"
    "        // viewport origin (physical pixels on a Retina swapchain, logical\n"
    "        // pixels inside logical-art offscreen FBOs); both uViewport and\n"
    "        // uCircleTrans are scaled by the active RenderState::pixelScale.\n"
    "        vec2 fc = gl_FragCoord.xy - uViewport;\n"
    "        float d = distance(fc, uCircleTrans.xy);\n"
    "        if (uCircleTrans.z <= 0.0 || d >= uCircleTrans.z)\n"
    "        {\n"
    "            // outside the circle of transparency: fully opaque\n"
    "            xuo_fragColor.a = 1.0;\n"
    "        }\n"
    "        else\n"
    "        {\n"
    "            // inside: alpha blended, staying fully transparent until the\n"
    "            // last FADE_START fraction of the radius, then easing strongly\n"
    "            // to opaque at the circle edge\n"
    "            const float FADE_START = 0.9;\n"
    "            float t = clamp((d / uCircleTrans.z - FADE_START) / (1.0 - FADE_START), 0.0, 1.0);\n"
    "            float fade = t * t * (3.0 - 2.0 * t);\n"
    "            xuo_fragColor.a = mix(xuo_fragColor.a, 1.0, fade);\n"
    "        }\n"
    "    }\n";

typedef struct sbuf_
{
    char *data;
    size_t len;
    size_t cap;
} sbuf;

static void sb_append(sbuf *b, const char *s)
{
    const size_t n = strlen(s);
    if (b->len + n + 1 > b->cap)
    {
        size_t cap = b->cap ? b->cap : 1024;
        while (cap < b->len + n + 1)
        {
            cap *= 2;
        }
        char *grown = (char *)realloc(b->data, cap);
        if (grown == NULL)
        {
            return;
        }
        b->data = grown;
        b->cap = cap;
    }
    memcpy(b->data + b->len, s, n + 1);
    b->len += n;
}

static void sb_printf(sbuf *b, const char *fmt, int value)
{
    char tmp[256];
    snprintf(tmp, sizeof(tmp), fmt, value);
    sb_append(b, tmp);
}

static void sb_begin(sbuf *b, const glctx_shader_dialect *d)
{
    memset(b, 0, sizeof(*b));
    sb_append(b, "#version ");
    sb_append(b, d->version);
    sb_append(b, "\n");
    sb_append(b, d->header_extra);
    sb_append(b,
              "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
              "precision highp float;\n"
              "#else\n"
              "precision mediump float;\n"
              "#endif\n");
}

// the fragment stage writes this name in both dialects
static void sb_fragment_output(sbuf *b)
{
    sb_append(b, "out highp vec4 xuo_fragColor;\n");
}

void shader_src_init(void)
{
    if (s_vertex != NULL)
    {
        return;
    }

    const glctx_shader_dialect *d = glctx_shader_dialect_get();
    sbuf v;
    sb_begin(&v, d);
    for (int i = 0; i < 5; ++i)
    {
        if (strchr(d->attribute, '=') != NULL)
        {
            // desktop/ES3: layout (location = N) in
            sb_printf(&v, d->attribute, i);
            sb_append(&v, ") in ");
        }
        else
        {
            sb_append(&v, d->attribute); // attribute / in / varying
        }
        sb_append(&v, s_attributes[i]);
        sb_append(&v, "\n");
    }
    sb_append(&v,
              "uniform mat4 uProjectionView;\n"
              "uniform mat4 uModel;\n");
    sb_append(&v, d->out);
    sb_append(&v, "vec2 vUV;\n");
    sb_append(&v, d->out);
    sb_append(&v, "vec4 vColor;\n");
    sb_append(&v, d->out);
    sb_append(&v, "vec3 vNormal;\n");
    sb_append(&v, d->out);
    sb_append(&v, "float vLayer;\n");
    sb_append(&v, "void main()\n{\n");
    sb_append(&v, VERTEX_BODY);
    sb_append(&v, "\n}\n");
    s_vertex = v.data;

    sbuf f;
    sb_begin(&f, d);
    sb_append(&f, d->in);
    sb_append(&f, "vec2 vUV;\n");
    sb_append(&f, d->in);
    sb_append(&f, "vec4 vColor;\n");
    sb_append(&f, d->in);
    sb_append(&f, "vec3 vNormal;\n");
    sb_append(&f, d->in);
    sb_append(&f, "float vLayer;\n");
    sb_fragment_output(&f);
    sb_append(&f,
              "uniform sampler2D uTex;\n"
              "uniform sampler2DArray uTexArray;\n"
              "uniform int uAlphaTestEnabled;\n"
              "uniform float uAlphaRef;\n"
              "uniform int drawMode;\n"
              "uniform float colors[96];\n"
              "uniform vec2 uViewport;\n"
              "uniform vec3 uCircleTrans;\n"
              "uniform vec3 uSunDir;\n"
              "uniform vec4 uRimLight;\n"
              "\n"
              "vec4 sampleTex(vec2 uv, float layer)\n"
              "{\n"
              "   if (layer >= 0.0)\n"
              "   {\n"
              "       return texture(uTexArray, vec3(uv, layer));\n"
              "   }\n"
              "   return texture(uTex, uv);\n"
              "}\n"
              "\n"
              "void main()\n{\n");
    sb_append(&f, FRAGMENT_BODY_PREFIX);
    sb_append(&f, FRAGMENT_BODY_SUFFIX);
    sb_append(&f, "\n}\n");
    s_fragment = f.data;

    sbuf fm;
    sb_begin(&fm, d);
    sb_append(&fm, d->in);
    sb_append(&fm, "vec2 vUV;\n");
    sb_append(&fm, d->in);
    sb_append(&fm, "vec4 vColor;\n");
    sb_append(&fm, d->in);
    sb_append(&fm, "vec3 vNormal;\n");
    sb_append(&fm, d->in);
    sb_append(&fm, "float vLayer;\n");
    sb_fragment_output(&fm);
    sb_append(&fm,
              "uniform sampler2D uTex;\n"
              "uniform sampler2DArray uTexArray;\n"
              "uniform sampler2DArray uNormalArray;\n"
              "uniform sampler2DArray uEmissiveArray;\n"
              "uniform sampler2D uNormalTex;\n"
              "uniform sampler2D uEmissiveTex;\n"
              "uniform int uAlphaTestEnabled;\n"
              "uniform float uAlphaRef;\n"
              "uniform int drawMode;\n"
              "uniform float colors[96];\n"
              "uniform vec2 uViewport;\n"
              "uniform vec3 uCircleTrans;\n"
              "uniform vec3 uSunDir;\n"
              "uniform vec4 uRimLight;\n"
              "uniform vec4 uMaterialParams;\n"
              "uniform vec4 uDomLightDir;\n"
              "uniform vec4 uDomLightColor;\n"
              "\n"
              "vec4 sampleTex(vec2 uv, float layer)\n"
              "{\n"
              "   if (layer >= 0.0)\n"
              "   {\n"
              "       return texture(uTexArray, vec3(uv, layer));\n"
              "   }\n"
              "   return texture(uTex, uv);\n"
              "}\n"
              "\n"
              "vec3 decodeNormalSample(vec4 raw, float isDxt5nm)\n"
              "{\n"
              "   vec3 n;\n"
              "   if (isDxt5nm > 0.5)\n"
              "   {\n"
              "       vec2 xy = vec2(raw.a * 2.0 - 1.0, raw.g * 2.0 - 1.0);\n"
              "       float z = sqrt(max(0.0, 1.0 - dot(xy, xy)));\n"
              "       n = vec3(xy, z);\n"
              "   }\n"
              "   else if (raw.b < 0.05)\n"
              "   {\n"
              "       vec2 xy = raw.rg * 2.0 - 1.0;\n"
              "       float z = sqrt(max(0.0, 1.0 - dot(xy, xy)));\n"
              "       n = vec3(xy, z);\n"
              "   }\n"
              "   else\n"
              "   {\n"
              "       n = raw.rgb * 2.0 - 1.0;\n"
              "   }\n"
              "   return normalize(n + vec3(0.0, 0.0, 1e-5));\n"
              "}\n"
              "\n"
              "void main()\n{\n");
    sb_append(&fm, FRAGMENT_BODY_PREFIX);
    sb_append(&fm, FRAGMENT_BODY_HD_MATERIAL);
    sb_append(&fm, FRAGMENT_BODY_SUFFIX);
    sb_append(&fm, "\n}\n");
    s_fragment_hd_material = fm.data;
}

const char *shader_src_vertex(void)
{
    shader_src_init();
    return s_vertex;
}

const char *shader_src_fragment(void)
{
    shader_src_init();
    return s_fragment;
}

const char *shader_src_fragment_hd_material(void)
{
    shader_src_init();
    return s_fragment_hd_material;
}
