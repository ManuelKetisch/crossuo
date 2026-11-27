// SPDX-License-Identifier: AGPL-3.0-or-later
// Offline-compiled Metal 3.0 world, Pass 1b, lighting & particle shaders for CrossUO SDL_GPU (MOD-030 / ADR-001b).
//
// SDL_GPU Metal Resource-Slot Contract (ADR-001b §3.4):
//   Vertex stage:
//     [[buffer(0)]]       : Vertex uniform block
//     [[stage_in]]        : Vertex attributes (SDL_GPU maps VB slot 0 -> [[buffer(14)]])
//   Fragment stage:
//     [[buffer(0)]]       : Fragment uniform block
//     [[texture(0..3)]]   : Sampled textures (0=albedo2D, 1=albedoArray, 2=normalArray, 3=emissiveArray)
//     [[sampler(0..3)]]   : Matching samplers

#include <metal_stdlib>
using namespace metal;

static inline float sanitize_range(float x, float lo, float hi)
{
    float clean = (isnan(x) || isinf(x)) ? 0.0f : x;
    return clamp(clean, lo, hi);
}

static inline float3 sanitize_hdr(float3 c, float hi)
{
    return float3(
        sanitize_range(c.x, 0.0f, hi),
        sanitize_range(c.y, 0.0f, hi),
        sanitize_range(c.z, 0.0f, hi));
}

// ===========================================================================
// 1. Unified World / Classic / HD 2D + 2DArray Shader (with _n / _e seam for MOD-033)
// ===========================================================================

struct WorldVSIn
{
    float3 inPos    [[attribute(0)]];
    float2 inUV     [[attribute(1)]];
    float4 inColor  [[attribute(2)]];
    float3 inNormal [[attribute(3)]];
    float  inLayer  [[attribute(4)]];
};

struct WorldVSOut
{
    float4 position [[position]];
    float2 uv;
    float4 color;
    float3 normal;
    float  layer;
};

struct WorldVertexUniforms
{
    float4x4 uProjectionView;
    float4x4 uModel;
};

struct WorldFragmentUniforms
{
    float4 colors[32];
    float2 uViewport;
    float  uAlphaRef;
    int    uAlphaTestEnabled;
    float4 uCircleTransAndMode; // xyz = uCircleTrans, w = float(drawMode)
    float4 uSunDir;             // xyz = uSunDir, w = materialArrayFlags (bit0: _n/_e active)
    float4 uRimLight;           // xyzw = uRimLight
};

// MOD-033 per-frame dominant point-light & _n/_e decode uniforms pushed to fragment slot 1
struct WorldMaterialUniforms
{
    float4 uDomLightDir;   // xyz = dominant local point-light dir, w = weight [0..1]
    float4 uDomLightColor; // rgb = dominant light color, a = specular relief intensity
    float4 uMaterialFlags; // x = normalIsDxt5nm (1=BC3 DXT5nm, 0=ASTC/RGBA8 RGB), y = emissiveScale, z = active, w = reserved
};

static inline float3 decode_world_normal(float4 raw, float isDxt5nm)
{
    float3 n;
    if (isDxt5nm > 0.5f)
    {
        float2 xy = float2(raw.a * 2.0f - 1.0f, raw.g * 2.0f - 1.0f);
        float z = sqrt(max(0.0f, 1.0f - dot(xy, xy)));
        n = float3(xy, z);
    }
    else if (raw.b < 0.05f)
    {
        float2 xy = raw.rg * 2.0f - 1.0f;
        float z = sqrt(max(0.0f, 1.0f - dot(xy, xy)));
        n = float3(xy, z);
    }
    else
    {
        n = raw.rgb * 2.0f - 1.0f;
    }
    return normalize(n + float3(0.0f, 0.0f, 1e-5f));
}

static inline float4 sample_world_tex(
    texture2d<float> uTex,
    sampler sTex,
    texture2d_array<float> uTexArray,
    sampler sTexArray,
    float2 uv,
    float layer)
{
    if (layer >= 0.0f)
    {
        return uTexArray.sample(sTexArray, uv, uint(max(layer + 0.5f, 0.0f)));
    }
    return uTex.sample(sTex, uv);
}

vertex WorldVSOut vs_hd2d_world(
    WorldVSIn in [[stage_in]],
    constant WorldVertexUniforms &u [[buffer(0)]])
{
    WorldVSOut out;
    out.uv = in.inUV;
    out.color = in.inColor;
    out.normal = in.inNormal;
    out.layer = in.inLayer;
    out.position = u.uProjectionView * u.uModel * float4(in.inPos, 1.0f);
    return out;
}

fragment float4 fs_hd2d_world(
    WorldVSOut in [[stage_in]],
    constant WorldFragmentUniforms &u [[buffer(0)]],
    constant WorldMaterialUniforms &mat [[buffer(1)]],
    texture2d<float> uTex [[texture(0)]],
    sampler sTex [[sampler(0)]],
    texture2d_array<float> uTexArray [[texture(1)]],
    sampler sTexArray [[sampler(1)]],
    texture2d_array<float> uNormalArray [[texture(2)]],
    sampler sNormalArray [[sampler(2)]],
    texture2d_array<float> uEmissiveArray [[texture(3)]],
    sampler sEmissiveArray [[sampler(3)]])
{
    float4 textureColor = sample_world_tex(uTex, sTex, uTexArray, sTexArray, in.uv, in.layer);
    if (u.uAlphaTestEnabled != 0 && textureColor.a <= u.uAlphaRef)
    {
        discard_fragment();
    }

    int drawMode = int(u.uCircleTransAndMode.w + (u.uCircleTransAndMode.w >= 0.0f ? 0.5f : -0.5f));
    int baseMode = drawMode;
    float checkTrans = 0.0f;
    if (drawMode >= 100)
    {
        checkTrans = 1.0f;
        baseMode = drawMode - 100;
    }

    float3 sunVec = u.uSunDir.xyz;
    float sunLen = length(sunVec);
    float3 lightDir = (sunLen > 0.0001f) ? (sunVec / sunLen) : normalize(float3(-1.0f, -1.0f, 0.5f));

    float4 fragColor;
    if (textureColor.a != 0.0f)
    {
        if (baseMode == 6 || baseMode == 7)
        {
            float3 nrm = normalize(in.normal);
            float light = max(dot(nrm, lightDir) + 0.5f, 0.0f);

            if (baseMode == 7)
            {
                int index = clamp(int(textureColor.r * 31.875f), 0, 31);
                fragColor = (float4(u.colors[index].rgb, textureColor.a) * in.color) * light;
            }
            else
            {
                fragColor = (textureColor * in.color) * light;
            }
        }
        else if (baseMode == 1 ||
                 (baseMode == 2 && textureColor.r == textureColor.g && textureColor.r == textureColor.b))
        {
            int index = clamp(int(textureColor.r * 31.875f), 0, 31);
            fragColor = float4(u.colors[index].rgb, textureColor.a) * in.color;
        }
        else if (baseMode == 4 || (baseMode == 3 && textureColor.r > 0.04f))
        {
            fragColor = float4(u.colors[30].rgb, textureColor.a) * in.color;
        }
        else if (baseMode > 9)
        {
            float red = textureColor.r;
            if (baseMode > 10)
            {
                if (baseMode > 11)
                {
                    red = 0.6f;
                }
                else
                {
                    red *= 0.5f;
                }
            }
            else
            {
                red *= 1.5f;
            }
            fragColor = float4(red, red, red, textureColor.a) * in.color;
        }
        else
        {
            fragColor = textureColor * in.color;
        }
    }
    else
    {
        fragColor = textureColor * in.color;
    }

    // MOD-033 _n / _e material array shading: active only when paired HD material arrays are bound
    // (uSunDir.w > 0.5) and sampling a 2D array layer. Stock 1x sprites bypass at zero cost, and
    // flat neutral normals (0,0,1) + neutral emissive (0,0,0,1) normalize cleanly to factor 1.0
    // for zero brightness/contrast seam beside neighboring stock tiles.
    if (mat.uMaterialFlags.z > 0.5f && u.uSunDir.w > 0.5f && in.layer >= 0.0f && textureColor.a > 0.05f && baseMode < 10)
    {
        uint layerIdx = uint(max(in.layer + 0.5f, 0.0f));
        float4 normSample = uNormalArray.sample(sNormalArray, in.uv, layerIdx);
        float4 emisSample = uEmissiveArray.sample(sEmissiveArray, in.uv, layerIdx);
        float3 mapN = decode_world_normal(normSample, mat.uMaterialFlags.x);
        float uvDxN = dfdx(in.uv.x);
        float flipXN = (abs(uvDxN) > 1e-6f) ? sign(uvDxN) : 1.0f;
        mapN.x *= flipXN;

        float3 sunL = normalize(float3(lightDir.x, lightDir.y, max(lightDir.z, 0.35f)));
        float sunNdotL = max(dot(mapN, sunL), 0.0f);
        float sunRatio = clamp(sunNdotL / max(sunL.z, 0.25f), 0.35f, 1.55f);

        float domW = (mat.uMaterialFlags.z > 0.5f) ? clamp(mat.uDomLightDir.w, 0.0f, 0.90f) : 0.0f;
        float3 domL = sunL;
        float diffuseFactor = sunRatio;
        if (domW > 0.001f)
        {
            domL = normalize(float3(mat.uDomLightDir.x, mat.uDomLightDir.y, max(mat.uDomLightDir.z, 0.35f)));
            float domNdotL = max(dot(mapN, domL), 0.0f);
            float domRatio = clamp(domNdotL / max(domL.z, 0.25f), 0.35f, 1.75f);
            diffuseFactor = mix(sunRatio, domRatio, clamp(domW, 0.0f, 0.85f));
        }

        float roughness = clamp(emisSample.a, 0.08f, 1.0f);
        float smoothness = 1.0f - roughness;
        float3 specTerm = float3(0.0f);
        if (smoothness > 0.001f)
        {
            float3 specL = (domW > 0.05f) ? normalize(mix(sunL, domL, domW)) : sunL;
            float3 halfV = normalize(specL + float3(0.0f, 0.0f, 1.0f));
            float ndoth = max(dot(mapN, halfV), 0.0f);
            float specPow = mix(8.0f, 96.0f, smoothness * smoothness);
            float specGain = smoothness * smoothness * 0.65f * max(mat.uDomLightColor.a, 0.5f);
            float3 specCol = mix(float3(1.0f, 0.96f, 0.90f), mat.uDomLightColor.rgb, clamp(domW, 0.0f, 0.85f));
            specTerm = specCol * (pow(ndoth, specPow) * specGain);
        }

        float emisScale = (mat.uMaterialFlags.y > 0.01f) ? mat.uMaterialFlags.y : 2.25f;
        float3 emisClean = max(emisSample.rgb - float3(0.015f), float3(0.0f)) / 0.985f;
        float3 emisTerm = sanitize_hdr(emisClean * emisScale, 16.0f);
        fragColor.rgb = sanitize_hdr(fragColor.rgb * diffuseFactor + specTerm + emisTerm, 16.0f);
    }

    // MOD-010 Ambient/Directional Sprite Rim-Lighting (Pass 1c upright sprites)
    if (u.uRimLight.a > 0.001f && (baseMode == 0 || baseMode == 1 || baseMode == 2) && textureColor.a > 0.5f)
    {
        float2 texSize = (in.layer >= 0.0f)
            ? float2(float(uTexArray.get_width()), float(uTexArray.get_height()))
            : float2(float(uTex.get_width()), float(uTex.get_height()));
        float2 texel = 1.0f / max(texSize, float2(1.0f));
        float uvDx = dfdx(in.uv.x);
        float flipX = (abs(uvDx) > 1e-6f) ? sign(uvDx) : 1.0f;
        float2 sun2d = float2(u.uSunDir.x * flipX, -u.uSunDir.z);
        float sLen = length(sun2d);
        float2 rimStep = ((sLen > 0.001f) ? (sun2d / sLen) : float2(-0.7071f, -0.7071f)) * texel;
        float2 uv1 = in.uv + rimStep;
        float2 uv2 = in.uv + float2(0.0f, -texel.y);
        float a1 = (uv1.x >= 0.0f && uv1.x <= 1.0f && uv1.y >= 0.0f && uv1.y <= 1.0f)
            ? sample_world_tex(uTex, sTex, uTexArray, sTexArray, uv1, in.layer).a : 0.0f;
        float a2 = (uv2.x >= 0.0f && uv2.x <= 1.0f && uv2.y >= 0.0f && uv2.y <= 1.0f)
            ? sample_world_tex(uTex, sTex, uTexArray, sTexArray, uv2, in.layer).a : 0.0f;
        float edge = clamp((1.0f - a1) * 0.70f + (1.0f - a2) * 0.30f, 0.0f, 1.0f);
        float rimLum = dot(fragColor.rgb, float3(0.299f, 0.587f, 0.114f));
        float rimFactor = edge * u.uRimLight.a * (0.55f + 0.45f * clamp(rimLum, 0.0f, 1.0f));
        fragColor.rgb += u.uRimLight.rgb * rimFactor;
    }

    if (checkTrans > 0.0f)
    {
        float2 fc = in.position.xy - u.uViewport;
        float d = distance(fc, u.uCircleTransAndMode.xy);
        if (u.uCircleTransAndMode.z <= 0.0f || d >= u.uCircleTransAndMode.z)
        {
            fragColor.a = 1.0f;
        }
        else
        {
            const float FADE_START = 0.9f;
            float t = clamp((d / u.uCircleTransAndMode.z - FADE_START) / (1.0f - FADE_START), 0.0f, 1.0f);
            float fade = t * t * (3.0f - 2.0f * t);
            fragColor.a = mix(fragColor.a, 1.0f, fade);
        }
    }

    return fragColor;
}

// ===========================================================================
// 2. MOD-008 Additive HDR Lightmap Point Lights
// ===========================================================================

struct LightVSIn
{
    float2 inNdcPos   [[attribute(0)]];
    float2 inLocalUV  [[attribute(1)]];
    float4 inRadiance [[attribute(2)]];
};

struct LightVSOut
{
    float4 position [[position]];
    float2 localUV;
    float4 radiance;
};

vertex LightVSOut vs_hd2d_light(LightVSIn in [[stage_in]])
{
    LightVSOut out;
    out.localUV = in.inLocalUV;
    out.radiance = in.inRadiance;
    out.position = float4(in.inNdcPos, 0.0f, 1.0f);
    return out;
}

fragment float4 fs_hd2d_light(LightVSOut in [[stage_in]])
{
    float r2 = dot(in.localUV, in.localUV);
    if (r2 >= 1.0f)
    {
        discard_fragment();
    }
    float r = sqrt(r2);
    float edge = 1.0f - r2;
    float window = edge * edge;
    float core = 1.0f / (1.0f + in.radiance.a * r2);
    float hotCore = smoothstep(0.45f, 0.0f, r) * 0.25f;
    float atten = window * (core + hotCore);
    return float4(sanitize_hdr(in.radiance.rgb * atten, 65504.0f), 1.0f);
}

// ===========================================================================
// 3. MOD-010 Pass 1b Stencil-Once Directional Shadows & Ground Contact AO
// ===========================================================================

struct ShadowVSIn
{
    float3 inPos     [[attribute(0)]];
    float2 inLocalUV [[attribute(1)]];
    float4 inParams  [[attribute(2)]];
};

struct ShadowVSOut
{
    float4 position [[position]];
    float2 localUV;
    float4 params;
};

struct Pass1bProjUniforms
{
    float4x4 uProjection;
};

struct ShadowFragUniforms
{
    int uPassMode;
    int _pad0;
    int _pad1;
    int _pad2;
};

vertex ShadowVSOut vs_hd2d_shadow(
    ShadowVSIn in [[stage_in]],
    constant Pass1bProjUniforms &u [[buffer(0)]])
{
    ShadowVSOut out;
    out.localUV = in.inLocalUV;
    out.params = in.inParams;
    out.position = u.uProjection * float4(in.inPos, 1.0f);
    return out;
}

fragment float4 fs_hd2d_shadow(
    ShadowVSOut in [[stage_in]],
    constant ShadowFragUniforms &u [[buffer(0)]])
{
    if (u.uPassMode == 0)
    {
        // Stencil-masked directional shadow silhouette (uniform density inside mask)
        float ex = in.localUV.x;
        float ey = (in.localUV.y - 0.5f) * 2.0f;
        float d2 = ex * ex + ey * ey;
        if (d2 >= 1.0f)
        {
            discard_fragment();
        }
        float alpha = sanitize_range(in.params.a, 0.0f, 1.0f);
        return float4(sanitize_hdr(in.params.rgb, 1.0f), alpha);
    }
    else
    {
        // Soft radial ground contact AO ellipse
        float r2 = dot(in.localUV, in.localUV);
        if (r2 >= 1.0f)
        {
            discard_fragment();
        }
        float edge = 1.0f - r2;
        float falloff = edge * edge;
        float alpha = sanitize_range(in.params.a * falloff, 0.0f, 1.0f);
        if (alpha <= 0.002f)
        {
            discard_fragment();
        }
        return float4(sanitize_hdr(in.params.rgb, 1.0f), alpha);
    }
}

// ===========================================================================
// 4. MOD-012 Pass 1b Animated IsWet Water Fresnel Shimmer, Caustics & Reflections
// ===========================================================================

struct WaterVSIn
{
    float3 inPos        [[attribute(0)]];
    float2 inWorldPos   [[attribute(1)]];
    float2 inLocalUV    [[attribute(2)]];
    float4 inShoreEdges [[attribute(3)]];
    float4 inParams     [[attribute(4)]];
};

struct WaterVSOut
{
    float4 position [[position]];
    float2 worldPos;
    float2 localUV;
    float4 shoreEdges;
    float4 params;
};

struct WaterFragUniforms
{
    int    uPassMode;
    float  uTime;
    int    uPointLightCount;
    int    _pad0;
    float4 uSunDir;
    float4 uSunGlintColor;
    float4 uWaveTint;
    float4 uFoamColor;
    float4 uFresnelParams;
    float4 uPointLightPosRad[16];
    float4 uPointLightColor[16];
};

vertex WaterVSOut vs_hd2d_water(
    WaterVSIn in [[stage_in]],
    constant Pass1bProjUniforms &u [[buffer(0)]])
{
    WaterVSOut out;
    out.worldPos = in.inWorldPos;
    out.localUV = in.inLocalUV;
    out.shoreEdges = in.inShoreEdges;
    out.params = in.inParams;
    out.position = u.uProjection * float4(in.inPos, 1.0f);
    return out;
}

fragment float4 fs_hd2d_water(
    WaterVSOut in [[stage_in]],
    constant WaterFragUniforms &u [[buffer(0)]])
{
    float t = u.uTime;
    float2 wp = in.worldPos;

    if (u.uPassMode == 1)
    {
        // Pass 2: Stencil-masked 2D inverted shoreline silhouette reflection
        float ripple = sin(wp.y * 14.0f - t * 3.6f + wp.x * 4.5f) * 0.14f
                     + sin(wp.x * 9.0f + t * 2.4f - wp.y * 6.0f) * 0.08f;
        float ux = in.localUV.x + ripple * (0.25f + 0.75f * in.localUV.y);
        float uy = (in.localUV.y - 0.5f) * 2.0f;
        float d2 = ux * ux * 1.15f + uy * uy;
        if (d2 >= 1.0f)
        {
            discard_fragment();
        }
        float softEdge = 1.0f - d2;
        float vFade = clamp(1.0f - in.localUV.y * 0.85f, 0.0f, 1.0f);
        float bandMod = 0.72f + 0.28f * sin(wp.y * 18.0f - t * 4.2f + wp.x * 5.0f);
        float alpha = sanitize_range(in.params.a * softEdge * vFade * bandMod, 0.0f, 0.45f);
        if (alpha <= 0.003f)
        {
            discard_fragment();
        }
        float3 col = sanitize_hdr(in.params.rgb, 1.0f);
        return float4(col * alpha, alpha);
    }

    // Pass 1: Continuous world-space multi-octave wave field & analytic normal
    float p1 = wp.x * 3.10f + wp.y * 2.35f - t * 1.65f;
    float p2 = wp.x * -2.20f + wp.y * 4.15f + t * 1.25f;
    float p3 = wp.x * 6.40f - wp.y * 5.30f - t * 2.40f;
    float w1 = sin(p1);
    float w2 = sin(p2);
    float w3 = sin(p3);
    float waveH = w1 * 0.50f + w2 * 0.32f + w3 * 0.18f;
    float dHdx = cos(p1) * (3.10f * 0.50f) + cos(p2) * (-2.20f * 0.32f) + cos(p3) * (6.40f * 0.18f);
    float dHdy = cos(p1) * (2.35f * 0.50f) + cos(p2) * (4.15f * 0.32f) + cos(p3) * (-5.30f * 0.18f);
    float waveScale = max(in.params.w, 0.25f);
    float3 N = normalize(float3(-dHdx * 0.14f * waveScale, -dHdy * 0.14f * waveScale, 1.0f));
    float3 V = normalize(float3(0.0f, 0.58f, 0.81f));
    float ndotv = clamp(dot(N, V), 0.0f, 1.0f);
    float oneMinus = 1.0f - ndotv;
    float fresnelPow = oneMinus * oneMinus * oneMinus * oneMinus * oneMinus;
    float fresnel = clamp(u.uFresnelParams.x + u.uFresnelParams.y * fresnelPow, 0.0f, 1.0f);

    // Subtle animated underwater caustic web
    float causticA = sin(wp.x * 5.2f + wp.y * 4.8f + t * 1.8f) * sin(wp.x * 4.1f - wp.y * 5.6f - t * 1.4f);
    float caustic = pow(clamp(causticA * 0.5f + 0.5f, 0.0f, 1.0f), 3.0f) * 0.22f;

    // Shoreline proximity & lapping foam/ripple rings (N=v==0, E=u==1, S=v==1, W=u==0)
    float dN = (in.shoreEdges.x > 0.5f) ? in.localUV.y : 1.0f;
    float dE = (in.shoreEdges.y > 0.5f) ? (1.0f - in.localUV.x) : 1.0f;
    float dS = (in.shoreEdges.z > 0.5f) ? (1.0f - in.localUV.y) : 1.0f;
    float dW = (in.shoreEdges.w > 0.5f) ? in.localUV.x : 1.0f;
    float edgeDist = min(min(dN, dE), min(dS, dW));
    float edgeProx = clamp(1.0f - edgeDist * 2.2f, 0.0f, 1.0f);
    float shoreProx = clamp(max(edgeProx, in.params.x * 0.72f), 0.0f, 1.0f);
    float rippleWave = sin(edgeDist * 22.0f - t * 3.1f + waveH * 1.8f) * 0.5f + 0.5f;
    float shoreBand = smoothstep(0.32f, 0.92f, shoreProx);
    float rippleRings = smoothstep(0.10f, 0.85f, shoreProx) * pow(max(rippleWave, 0.0f), 2.4f) * 0.65f;
    float foamMask = clamp((shoreBand * (0.55f + 0.45f * rippleWave) + rippleRings) * u.uFoamColor.a, 0.0f, 0.85f);

    // Sun / moon directional Fresnel specular glints (HDR peaks > 1.15 for Karis bloom)
    float3 L = normalize(float3(u.uSunDir.x, u.uSunDir.y, max(u.uSunDir.z, 0.25f)));
    float3 H = normalize(L + V);
    float ndoth = clamp(dot(N, H), 0.0f, 1.0f);
    float specTight = pow(ndoth, 36.0f);
    float specBroad = pow(ndoth, 8.0f) * 0.24f;
    float crestSparkle = smoothstep(0.28f, 0.92f, waveH * 0.5f + 0.5f);
    float sunGlint = (specTight * (0.65f + 1.35f * crestSparkle) + specBroad)
                   * (0.35f + 0.65f * fresnel) * u.uSunGlintColor.a;
    float3 addRgb = u.uSunGlintColor.rgb * sunGlint;

    // Nearby HDR point-light lantern/torch/spell reflections & specular glints
    float3 lightRefl = float3(0.0f);
    for (int i = 0; i < 16; ++i)
    {
        if (i >= u.uPointLightCount)
        {
            break;
        }
        float4 lp = u.uPointLightPosRad[i];
        float4 lc = u.uPointLightColor[i];
        float2 delta = wp - lp.xy;
        float alongDown = (delta.x + delta.y) * 0.7071f;
        float across = (delta.x - delta.y) * 0.7071f + dHdx * 0.28f;
        float rad = max(lp.z, 1.5f);
        float dist = length(delta);
        float radialFalloff = clamp(1.0f - dist / rad, 0.0f, 1.0f);
        radialFalloff = radialFalloff * radialFalloff;
        float streakWidth = exp(-(across * across) / max(0.35f, rad * 0.22f));
        float streakLen = (alongDown > -0.6f)
            ? exp(-max(alongDown, 0.0f) / max(1.2f, rad * 0.75f))
            : exp(alongDown * 2.2f);
        float shimmer = 0.55f + 0.45f * sin(wp.y * 11.0f + wp.x * 7.0f - t * 3.8f + float(i));
        float reflStrength = (streakWidth * streakLen * (0.65f + 0.55f * fresnel) * shimmer
                            + radialFalloff * 0.35f * (0.5f + 0.5f * crestSparkle)) * lp.w * lc.a;
        lightRefl += lc.rgb * reflStrength;
    }
    addRgb += lightRefl;

    float hdrCap = max(u.uFresnelParams.z, 0.5f);
    addRgb = sanitize_hdr(addRgb, hdrCap);

    // Base water shimmer + caustic tint + shoreline foam (premultiplied alpha)
    float waveShade = 0.65f + 0.35f * waveH;
    float3 baseCol = u.uWaveTint.rgb * (waveShade + caustic) + float3(0.06f, 0.14f, 0.18f) * fresnel;
    float baseAlpha = clamp(u.uWaveTint.a * (0.55f + 0.45f * fresnel + caustic * 0.6f), 0.0f, 0.42f);
    float outAlpha = sanitize_range(clamp(baseAlpha + foamMask * 0.48f, 0.0f, 0.68f), 0.0f, 0.68f);
    float3 premulTint = baseCol * baseAlpha + u.uFoamColor.rgb * (foamMask * 0.48f);
    float3 outRgb = sanitize_hdr(premulTint + addRgb, hdrCap);
    return float4(outRgb, outAlpha);
}

// ===========================================================================
// 5. MOD-024 Pass 1b Ground Telegraphs (All 4 Analytical SDFs: Circle/Cone/Line/Ring)
// ===========================================================================

struct TelegraphVSIn
{
    float3 inPos       [[attribute(0)]];
    float2 inWorldPos  [[attribute(1)]];
    float4 inCenterRad [[attribute(2)]];
    float4 inAngleArc  [[attribute(3)]];
    float4 inState     [[attribute(4)]];
};

struct TelegraphVSOut
{
    float4 position [[position]];
    float2 worldPos;
    float4 centerRad;
    float4 angleArc;
    float4 state;
};

struct TelegraphFragUniforms
{
    int   uPassMode;
    float uTime;
    int   uPreset;
    int   _pad0;
};

vertex TelegraphVSOut vs_hd2d_telegraph(
    TelegraphVSIn in [[stage_in]],
    constant Pass1bProjUniforms &u [[buffer(0)]])
{
    TelegraphVSOut out;
    out.worldPos = in.inWorldPos;
    out.centerRad = in.inCenterRad;
    out.angleArc = in.inAngleArc;
    out.state = in.inState;
    out.position = u.uProjection * float4(in.inPos, 1.0f);
    return out;
}

fragment float4 fs_hd2d_telegraph(
    TelegraphVSOut in [[stage_in]],
    constant TelegraphFragUniforms &u [[buffer(0)]])
{
    if (u.uPassMode == 1)
    {
        return float4(sanitize_hdr(in.centerRad.rgb, 1.0f), 1.0f);
    }

    float2 p = in.worldPos - in.centerRad.xy;
    float primary = max(in.centerRad.z, 0.05f);
    float secondary = max(in.centerRad.w, 0.0f);
    float2 dir = in.angleArc.xy;
    float along = p.x * dir.x + p.y * dir.y;
    float across = -p.x * dir.y + p.y * dir.x;
    float dist = length(p);
    int shape = int(in.state.x + 0.5f);
    int danger = int(in.state.y + 0.5f);
    float progress = sanitize_range(in.state.z, 0.0f, 1.0f);
    float flash = sanitize_range(in.state.w, 0.0f, 1.0f);

    float sd = 100.0f;
    float fillCoord = 0.0f;
    if (shape == 0)
    {
        // Circle
        sd = dist - primary;
        fillCoord = clamp(dist / primary, 0.0f, 1.0f);
    }
    else if (shape == 1)
    {
        // Cone (0 deg = +X East clockwise in UO Y-down)
        float cosH = in.angleArc.z;
        float sinH = in.angleArc.w;
        if (cosH > 1.5f)
        {
            discard_fragment();
        }
        else if (cosH < -1.5f)
        {
            sd = dist - primary;
        }
        else
        {
            float2 q = float2(along, abs(across));
            float2 c = float2(cosH, sinH);
            float proj = clamp(dot(q, c), 0.0f, primary);
            float dRay = length(q - c * proj);
            float wedgeSign = ((c.x * q.y - c.y * q.x) > 0.0f) ? 1.0f : -1.0f;
            sd = max(dist - primary, dRay * wedgeSign);
        }
        fillCoord = clamp(dist / primary, 0.0f, 1.0f);
    }
    else if (shape == 2)
    {
        // Line (oriented rectangle: along in [0, primary], |across| <= halfWidth)
        float halfLen = primary * 0.5f;
        float halfW = max(secondary, 0.08f);
        float2 q = float2(abs(along - halfLen) - halfLen, abs(across) - halfW);
        sd = length(max(q, float2(0.0f))) + min(max(q.x, q.y), 0.0f);
        fillCoord = clamp(along / primary, 0.0f, 1.0f);
    }
    else
    {
        // Ring (annulus between inner=secondary and outer=primary)
        if (secondary > primary)
        {
            discard_fragment();
        }
        sd = max(dist - primary, secondary - dist);
        fillCoord = clamp((dist - secondary) / max(primary - secondary, 0.05f), 0.0f, 1.0f);
    }

    if (sd > 0.24f)
    {
        discard_fragment();
    }

    float aa = sanitize_range(fwidth(sd), 0.018f, 0.085f);
    float inside = 1.0f - smoothstep(-aa, aa, sd);

    float3 fillCol = float3(0.86f, 0.16f, 0.10f);
    float3 rimCol  = float3(1.38f, 0.38f, 0.18f);
    if (danger == 1)
    {
        fillCol = float3(0.76f, 0.12f, 0.86f);
        rimCol  = float3(1.44f, 0.34f, 1.52f);
    }
    else if (danger == 2)
    {
        fillCol = float3(0.96f, 0.60f, 0.10f);
        rimCol  = float3(1.46f, 0.98f, 0.26f);
    }
    else if (danger == 3)
    {
        fillCol = float3(0.14f, 0.86f, 0.42f);
        rimCol  = float3(0.36f, 1.38f, 0.72f);
    }

    float gothicBoost = (u.uPreset == 2) ? 1.08f : 1.00f;
    float borderW = (danger == 1) ? 0.145f : 0.115f;
    float borderRing = inside * (1.0f - smoothstep(borderW - aa, borderW + aa, -sd));
    float innerBevel = inside * exp(-abs(-sd - borderW * 1.45f) * 32.0f) * 0.42f;
    float outerHalo = exp(-max(sd, 0.0f) * 16.0f) * (1.0f - smoothstep(0.0f, 0.22f, sd)) * 0.36f;

    float sweepFill = inside * (1.0f - smoothstep(progress - 0.06f, progress + 0.02f, fillCoord));
    float sweepWave = inside * exp(-abs(fillCoord - progress) * 24.0f) * smoothstep(0.02f, 0.12f, progress);

    float chevron = 0.0f;
    if (shape == 1 || shape == 2)
    {
        float chevPhase = sin((along * 3.6f - u.uTime * 5.2f) - abs(across) * 2.1f);
        chevron = inside * smoothstep(0.62f, 0.96f, chevPhase) * 0.26f;
    }

    float urgency = smoothstep(0.70f, 1.0f, progress);
    float pulse = 1.0f + urgency * (0.24f * sin(u.uTime * 18.0f));

    float bodyAlpha = inside * (0.14f + 0.28f * sweepFill + 0.12f * chevron);
    float rimAlpha = clamp(borderRing * 0.82f + sweepWave * 0.55f + innerBevel * 0.35f + outerHalo * 0.50f, 0.0f, 0.92f);
    float outAlpha = sanitize_range(max(bodyAlpha, rimAlpha), 0.0f, 0.94f);
    float3 bodyRgb = fillCol * (0.85f + 0.35f * sweepFill + 0.25f * chevron) * bodyAlpha;
    float3 rimRgb = rimCol * gothicBoost * pulse * (borderRing * 0.95f + sweepWave * 0.72f + innerBevel * 0.45f + outerHalo * 0.58f);
    float3 outRgb = bodyRgb + rimRgb;

    if (flash > 0.001f)
    {
        float f2 = flash * flash;
        float3 burstCol = mix(rimCol, float3(1.75f, 1.65f, 1.50f), 0.55f * flash);
        float burstMask = inside * (0.65f + 0.35f * borderRing) + outerHalo * 0.9f;
        outRgb = outRgb * (1.0f - 0.5f * flash) + burstCol * (burstMask * f2 * 1.15f);
        outAlpha = sanitize_range(max(outAlpha, burstMask * f2 * 0.92f), 0.0f, 0.96f);
    }

    if (outAlpha <= 0.003f)
    {
        discard_fragment();
    }
    return float4(sanitize_hdr(outRgb, 2.2f), outAlpha);
}

// ===========================================================================
// 6. MOD-013 GPU Weather & Spell Particles (6 Procedural Shapes, <= 2 Draw Batches)
// ===========================================================================

struct ParticleVSIn
{
    float2 inNdcPos  [[attribute(0)]];
    float2 inLocalUV [[attribute(1)]];
    float4 inColor   [[attribute(2)]];
    float2 inMeta    [[attribute(3)]];
};

struct ParticleVSOut
{
    float4 position [[position]];
    float2 localUV;
    float4 color;
    float2 meta;
};

vertex ParticleVSOut vs_hd2d_particle(ParticleVSIn in [[stage_in]])
{
    ParticleVSOut out;
    out.localUV = in.inLocalUV;
    out.color = in.inColor;
    out.meta = in.inMeta;
    out.position = float4(in.inNdcPos, 0.0f, 1.0f);
    return out;
}

fragment float4 fs_hd2d_particle(ParticleVSOut in [[stage_in]])
{
    float kind = in.meta.x;
    float age = clamp(in.meta.y, 0.0f, 1.0f);
    float alpha = 0.0f;
    float3 rgb = sanitize_hdr(in.color.rgb, 65504.0f);
    float baseA = sanitize_range(in.color.a, 0.0f, 1.0f);

    if (kind < 0.5f)
    {
        // 0: RainStreak
        float coreX = smoothstep(1.0f, 0.0f, abs(in.localUV.x));
        float headY = smoothstep(1.0f, 0.45f, in.localUV.y);
        float tailY = smoothstep(-1.0f, 0.35f, in.localUV.y);
        alpha = coreX * coreX * headY * tailY * baseA;
    }
    else if (kind < 1.5f)
    {
        // 1: RainSplash
        float r = length(in.localUV);
        float ringRadius = 0.18f + age * 0.72f;
        float ringDist = (r - ringRadius) / 0.14f;
        float ringBand = exp(-(ringDist * ringDist));
        float fade = (1.0f - age) * smoothstep(0.0f, 0.15f, age);
        alpha = ringBand * fade * baseA;
    }
    else if (kind < 2.5f)
    {
        // 2: Snow
        float r = length(in.localUV);
        if (r >= 1.0f)
        {
            discard_fragment();
        }
        float soft = smoothstep(1.0f, 0.12f, r);
        float core = smoothstep(0.45f, 0.0f, r) * 0.35f;
        alpha = clamp(soft * soft + core, 0.0f, 1.0f) * baseA;
    }
    else if (kind < 3.5f)
    {
        // 3: DustMote
        float r = length(in.localUV);
        if (r >= 1.0f)
        {
            discard_fragment();
        }
        float wisp = exp(-r * r * 3.4f) * smoothstep(1.0f, 0.2f, r);
        float env = smoothstep(0.0f, 0.22f, age) * smoothstep(1.0f, 0.72f, age);
        alpha = wisp * env * baseA;
    }
    else if (kind < 4.5f)
    {
        // 4: Ember (additive HDR, sRGB-encoded for Scene FBO)
        float r = length(in.localUV);
        if (r >= 1.0f)
        {
            discard_fragment();
        }
        float halo = exp(-r * r * 4.5f) * smoothstep(1.0f, 0.15f, r);
        float hot = smoothstep(0.38f, 0.0f, r);
        float env = smoothstep(0.0f, 0.15f, age) * (1.0f - age * age);
        float energy = (halo * 0.60f + hot * 0.75f) * env * baseA;
        float3 linHDR = sanitize_hdr(rgb * energy + float3(hot * 0.22f * env * baseA), 3.2f);
        float3 encoded = pow(max(linHDR, float3(0.0f)), float3(1.0f / 2.2f));
        return float4(sanitize_hdr(encoded, 65504.0f), 1.0f);
    }
    else
    {
        // 5: SpellSpark (additive HDR, sRGB-encoded for Scene FBO)
        float r = length(float2(in.localUV.x * 1.15f, in.localUV.y));
        if (r >= 1.0f)
        {
            discard_fragment();
        }
        float core = exp(-r * r * 5.2f) * smoothstep(1.0f, 0.1f, r);
        float glint = smoothstep(0.32f, 0.0f, r);
        float env = (1.0f - age) * (1.0f - 0.35f * age);
        float energy = (core * 0.65f + glint * 0.80f) * env * baseA;
        float3 linHDR = sanitize_hdr(rgb * energy + float3(glint * 0.25f * env * baseA), 3.2f);
        float3 encoded = pow(max(linHDR, float3(0.0f)), float3(1.0f / 2.2f));
        return float4(sanitize_hdr(encoded, 65504.0f), 1.0f);
    }

    if (alpha <= 0.002f)
    {
        discard_fragment();
    }
    return float4(sanitize_hdr(rgb, 65504.0f), sanitize_range(alpha, 0.0f, 1.0f));
}
