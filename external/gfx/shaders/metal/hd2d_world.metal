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
    float4 uMaterialFlags; // x = normalIsDxt5nm (1=BC3 DXT5nm, 0=ASTC/RGBA8 RGB), y = emissiveScale, z = active, w = tierBActive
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
    // Evaluate screen-space UV derivatives strictly in uniform control flow (MSL 3.0 §6.9.1)
    // before any alpha-test discard or branching; reused for 4x box prefilter, normal X-flip, & rim.
    const float2 uvDx = dfdx(in.uv);
    const float2 uvDy = dfdy(in.uv);

    int drawMode = int(u.uCircleTransAndMode.w + (u.uCircleTransAndMode.w >= 0.0f ? 0.5f : -0.5f));
    int baseMode = drawMode;
    float checkTrans = 0.0f;
    if (drawMode >= 100)
    {
        checkTrans = 1.0f;
        baseMode = drawMode - 100;
    }

    bool useBoxFilter = false;
    bool useBox2D = false;
    uint layerIdxSafe = 0u;
    float2 boxO0 = in.uv;
    float2 boxO1 = in.uv;
    float2 boxO2 = in.uv;
    float2 boxO3 = in.uv;
    if (in.layer >= 0.0f && u.uSunDir.w > 0.5f && uTexArray.get_num_mip_levels() <= 1u)
    {
        layerIdxSafe = uint(max(in.layer + 0.5f, 0.0f));
        float2 arrSize = float2(float(uTexArray.get_width()), float(uTexArray.get_height()));
        float footprint = max(length(uvDx * arrSize), length(uvDy * arrSize));
        if (footprint > 1.5f)
        {
            useBoxFilter = true;
            // Clamp per-axis tap step to <= 1.5 texels so steeply foreshortened cliffs never
            // sample past the +4px uncompressed array gutter into unrelated/empty bucket texels.
            float2 maxStep = float2(1.5f) / max(arrSize, float2(1.0f));
            float2 stepX = clamp(0.25f * uvDx, -maxStep, maxStep);
            float2 stepY = clamp(0.25f * uvDy, -maxStep, maxStep);
            boxO0 = clamp(in.uv - stepX - stepY, float2(0.0f), float2(1.0f));
            boxO1 = clamp(in.uv + stepX - stepY, float2(0.0f), float2(1.0f));
            boxO2 = clamp(in.uv - stepX + stepY, float2(0.0f), float2(1.0f));
            boxO3 = clamp(in.uv + stepX + stepY, float2(0.0f), float2(1.0f));
        }
    }
    else if (in.layer < 0.0f && baseMode < 10 && uTex.get_num_mip_levels() <= 1u)
    {
        // Also prefilter standalone 2D HD textures (e.g. >512px or LRU fallback) when minified.
        float2 texSize = float2(float(uTex.get_width()), float(uTex.get_height()));
        float footprint = max(length(uvDx * texSize), length(uvDy * texSize));
        if (footprint > 1.75f)
        {
            useBox2D = true;
            float2 maxStep = float2(1.5f) / max(texSize, float2(1.0f));
            float2 stepX = clamp(0.25f * uvDx, -maxStep, maxStep);
            float2 stepY = clamp(0.25f * uvDy, -maxStep, maxStep);
            boxO0 = clamp(in.uv - stepX - stepY, float2(0.0f), float2(1.0f));
            boxO1 = clamp(in.uv + stepX - stepY, float2(0.0f), float2(1.0f));
            boxO2 = clamp(in.uv - stepX + stepY, float2(0.0f), float2(1.0f));
            boxO3 = clamp(in.uv + stepX + stepY, float2(0.0f), float2(1.0f));
        }
    }

    float4 textureColor;
    float4 boxAlphas = float4(1.0f);
    if (useBoxFilter)
    {
        // 4-tap alpha-weighted box prefilter eliminates 4:1 minification shimmer on un-mipmapped
        // 4x HD textures under SmoothCamera panning without dark transparent-edge halos.
        float4 t0 = uTexArray.sample(sTexArray, boxO0, layerIdxSafe);
        float4 t1 = uTexArray.sample(sTexArray, boxO1, layerIdxSafe);
        float4 t2 = uTexArray.sample(sTexArray, boxO2, layerIdxSafe);
        float4 t3 = uTexArray.sample(sTexArray, boxO3, layerIdxSafe);
        boxAlphas = float4(t0.a, t1.a, t2.a, t3.a);
        float aSum = t0.a + t1.a + t2.a + t3.a;
        float3 avgRgb = (aSum > 1e-4f)
            ? ((t0.rgb * t0.a + t1.rgb * t1.a + t2.rgb * t2.a + t3.rgb * t3.a) / aSum)
            : ((t0.rgb + t1.rgb + t2.rgb + t3.rgb) * 0.25f);
        textureColor = float4(avgRgb, aSum * 0.25f);
    }
    else if (useBox2D)
    {
        float4 t0 = uTex.sample(sTex, boxO0);
        float4 t1 = uTex.sample(sTex, boxO1);
        float4 t2 = uTex.sample(sTex, boxO2);
        float4 t3 = uTex.sample(sTex, boxO3);
        boxAlphas = float4(t0.a, t1.a, t2.a, t3.a);
        float aSum = t0.a + t1.a + t2.a + t3.a;
        float3 avgRgb = (aSum > 1e-4f)
            ? ((t0.rgb * t0.a + t1.rgb * t1.a + t2.rgb * t2.a + t3.rgb * t3.a) / aSum)
            : ((t0.rgb + t1.rgb + t2.rgb + t3.rgb) * 0.25f);
        textureColor = float4(avgRgb, aSum * 0.25f);
    }
    else
    {
        textureColor = sample_world_tex(uTex, sTex, uTexArray, sTexArray, in.uv, in.layer);
    }
    // Crisp alpha cutout for linear/box-filtered HD textures when default alphaRef==0:
    // eliminates 1-2px opaque bilinear edge bloat around leaves/ferns/roof eaves while
    // keeping adjacent flat land diamond seams (alpha ~= 0.50 > 0.35) completely watertight.
    const float effectiveAlphaRef =
        (u.uAlphaTestEnabled != 0 && u.uAlphaRef <= 0.001f && baseMode < 10 &&
         ((in.layer >= 0.0f && u.uSunDir.w > 0.5f) || useBox2D))
            ? 0.35f
            : u.uAlphaRef;
    if (u.uAlphaTestEnabled != 0 && textureColor.a <= effectiveAlphaRef)
    {
        discard_fragment();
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
            // Normalize flat-ground (0,0,1) response to UO's classic baseline (1/3 + 0.5 = 0.833333)
            // so stretched SDM_LAND tiles (texmaps.mul) match adjacent flat DrawLandArt tiles seamlessly
            // across all dynamic time-of-day sun elevations while preserving slope shading.
            const float kClassicFlatZ = 0.33333334f;
            float rawLandLight = dot(nrm, lightDir) + (0.5f + kClassicFlatZ - lightDir.z);
            // Keep steep stretched cliff embankments sculpted and readable (never crushed to 0.0 black)
            // while matching flat ground (0.8333) seamlessly with adjacent DrawLandArt tiles.
            float light = (mat.uMaterialFlags.w > 0.5f)
                ? clamp(mix(0.83333334f, rawLandLight, 0.50f), 0.48f, 1.12f)
                : clamp(rawLandLight, 0.36f, 1.22f);

            if (baseMode == 7)
            {
                int index = clamp(int(textureColor.r * 31.875f), 0, 31);
                fragColor = float4((u.colors[index].rgb * in.color.rgb) * light, textureColor.a * in.color.a);
            }
            else
            {
                fragColor = float4((textureColor.rgb * in.color.rgb) * light, textureColor.a * in.color.a);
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

    const bool tierBActive = (mat.uMaterialFlags.w > 0.5f);
    float3 emisTerm = float3(0.0f);

    // MOD-033 _n / _e material array shading: active only when paired HD material arrays are bound
    // (uSunDir.w > 0.5) and sampling a 2D array layer. Stock 1x sprites bypass at zero cost, and
    // flat neutral normals (0,0,1) + neutral emissive (0,0,0,1) normalize cleanly to factor 1.0
    // for zero brightness/contrast seam beside neighboring stock tiles.
    if (mat.uMaterialFlags.z > 0.5f && u.uSunDir.w > 0.5f && in.layer >= 0.0f && textureColor.a > 0.05f && baseMode < 10)
    {
        uint layerIdx = uint(max(in.layer + 0.5f, 0.0f));
        float3 mapN;
        const float boxASum = boxAlphas.x + boxAlphas.y + boxAlphas.z + boxAlphas.w;
        if (useBoxFilter && uNormalArray.get_num_mip_levels() <= 1u)
        {
            float3 n0 = decode_world_normal(uNormalArray.sample(sNormalArray, boxO0, layerIdx), mat.uMaterialFlags.x);
            float3 n1 = decode_world_normal(uNormalArray.sample(sNormalArray, boxO1, layerIdx), mat.uMaterialFlags.x);
            float3 n2 = decode_world_normal(uNormalArray.sample(sNormalArray, boxO2, layerIdx), mat.uMaterialFlags.x);
            float3 n3 = decode_world_normal(uNormalArray.sample(sNormalArray, boxO3, layerIdx), mat.uMaterialFlags.x);
            float3 nAvg = (boxASum > 1e-4f)
                ? (n0 * boxAlphas.x + n1 * boxAlphas.y + n2 * boxAlphas.z + n3 * boxAlphas.w)
                : (n0 + n1 + n2 + n3);
            mapN = normalize(nAvg + float3(0.0f, 0.0f, 1e-5f));
        }
        else
        {
            float4 normSample = uNormalArray.sample(sNormalArray, in.uv, layerIdx);
            mapN = decode_world_normal(normSample, mat.uMaterialFlags.x);
        }

        float4 emisSample;
        if (useBoxFilter && uEmissiveArray.get_num_mip_levels() <= 1u)
        {
            float4 e0 = uEmissiveArray.sample(sEmissiveArray, boxO0, layerIdx);
            float4 e1 = uEmissiveArray.sample(sEmissiveArray, boxO1, layerIdx);
            float4 e2 = uEmissiveArray.sample(sEmissiveArray, boxO2, layerIdx);
            float4 e3 = uEmissiveArray.sample(sEmissiveArray, boxO3, layerIdx);
            emisSample = (boxASum > 1e-4f)
                ? ((e0 * boxAlphas.x + e1 * boxAlphas.y + e2 * boxAlphas.z + e3 * boxAlphas.w) / boxASum)
                : (0.25f * (e0 + e1 + e2 + e3));
        }
        else
        {
            emisSample = uEmissiveArray.sample(sEmissiveArray, in.uv, layerIdx);
        }

        float flipXN = (abs(uvDx.x) > 1e-6f) ? sign(uvDx.x) : 1.0f;
        mapN.x *= flipXN;

        float3 sunL = normalize(float3(lightDir.x, lightDir.y, max(lightDir.z, 0.35f)));
        float sunNdotL = max(dot(mapN, sunL), 0.0f);
        float sunRatio = clamp(sunNdotL / max(sunL.z, 0.25f), 0.35f, 1.55f);

        // In Tier B, DeferredPbrLighting evaluates per-pixel 3D point lights; gate global dominant
        // light off here so walking past lampposts never shifts _n lighting screen-wide.
        float domW = tierBActive ? 0.0f : clamp(mat.uDomLightDir.w, 0.0f, 0.90f);
        float3 domL = sunL;
        float rawDiffuse = sunRatio;
        if (domW > 0.001f)
        {
            domL = normalize(float3(mat.uDomLightDir.x, mat.uDomLightDir.y, max(mat.uDomLightDir.z, 0.35f)));
            float domNdotL = max(dot(mapN, domL), 0.0f);
            float domRatio = clamp(domNdotL / max(domL.z, 0.25f), 0.35f, 1.75f);
            rawDiffuse = mix(sunRatio, domRatio, clamp(domW, 0.0f, 0.85f));
        }

        // Preserve strong, unmistakable 4x _n tangent-space normal relief (bricks, shingles,
        // wood planks, cobbles) in both Tier A and Tier B, since DeferredPbrLighting only reads
        // coarse 3D proxy normals from DioramaGBuffer. Cap non-emissive output strictly below
        // Tier B's 1.12 emissive threshold so sunlit plaster walls never false-bloom.
        float diffuseFactor = tierBActive
            ? clamp(mix(1.0f, rawDiffuse, 0.65f), 0.62f, 1.24f)
            : clamp(mix(1.0f, rawDiffuse, 0.80f), 0.50f, 1.32f);

        float roughness = clamp(emisSample.a, 0.08f, 1.0f);
        float smoothness = 1.0f - roughness;
        float baseLuma = dot(fragColor.rgb, float3(0.2126f, 0.7152f, 0.0722f));
        float3 specTerm = float3(0.0f);
        if (smoothness > 0.001f && baseLuma > 0.02f)
        {
            // Weight and subtly tint specular by surface albedo luminance so dark wrought-iron
            // lampposts keep a restrained dark satin sheen instead of glowing cyan/white, while
            // glossy marble, brass, gold, armor, water, and varnished wood show crisp PBR glints.
            float albedoSpecMask =
                smoothstep(0.04f, 0.34f, baseLuma) * (0.26f + 0.74f * clamp(baseLuma, 0.0f, 1.0f));
            float3 albedoTint = mix(
                float3(1.0f),
                clamp(fragColor.rgb / max(baseLuma, 0.14f), float3(0.55f), float3(1.35f)),
                0.38f);
            float3 specL = (domW > 0.05f) ? normalize(mix(sunL, domL, domW)) : sunL;
            float3 halfV = normalize(specL + float3(0.0f, 0.0f, 1.0f));
            float ndoth = max(dot(mapN, halfV), 0.0f);
            float s2 = smoothness * smoothness;
            float specPow = mix(12.0f, 112.0f, s2);
            float glossSheen = 1.0f + smoothstep(0.52f, 0.88f, smoothness) * 0.55f;
            float specBaseGain = tierBActive ? 0.52f : 0.68f;
            float specGain = s2 * specBaseGain * glossSheen *
                             clamp(mat.uDomLightColor.a, 0.60f, 1.15f) * albedoSpecMask;
            float3 specCol = mix(
                float3(1.0f, 0.95f, 0.86f), mat.uDomLightColor.rgb, clamp(domW, 0.0f, 0.75f)) *
                albedoTint;
            specTerm = specCol * (pow(ndoth, specPow) * specGain);
        }

        float emisScale = (mat.uMaterialFlags.y > 0.01f) ? mat.uMaterialFlags.y : 2.25f;
        float3 emisClean = max(emisSample.rgb - float3(0.02f), float3(0.0f)) / 0.98f;
        emisTerm = sanitize_hdr(emisClean * emisScale, 12.0f);

        // Keep non-emissive shaded albedo strictly below Tier B's 1.12 HDR emissive threshold.
        float nonEmisCap = tierBActive ? 1.06f : 1.08f;
        fragColor.rgb = sanitize_hdr(min(fragColor.rgb * diffuseFactor + specTerm, float3(nonEmisCap)), nonEmisCap);
    }

    // MOD-010 Ambient/Directional Sprite Rim-Lighting (Pass 1c upright sprites)
    // Restrict silhouette-alpha rim detection to standalone upright sprites (characters/mobiles,
    // in.layer < 0) so tiled roof shingle rows and masonry wall segments in uTexArray never get
    // bright ghosted rim outlines stamped across internal tile-canvas alpha seams.
    if (u.uRimLight.a > 0.001f && in.layer < 0.0f && (baseMode == 0 || baseMode == 1 || baseMode == 2) && textureColor.a > 0.5f)
    {
        float2 texSize = float2(float(uTex.get_width()), float(uTex.get_height()));
        float2 texel = 1.0f / max(texSize, float2(1.0f));
        float flipX = (abs(uvDx.x) > 1e-6f) ? sign(uvDx.x) : 1.0f;
        float2 sun2d = float2(u.uSunDir.x * flipX, -u.uSunDir.z);
        float sLen = length(sun2d);
        float2 rimStep = ((sLen > 0.001f) ? (sun2d / sLen) : float2(-0.7071f, -0.7071f)) * texel;
        float2 uv1 = in.uv + rimStep;
        float2 uv2 = in.uv + float2(0.0f, -texel.y);
        float a1 = (uv1.x >= 0.0f && uv1.x <= 1.0f && uv1.y >= 0.0f && uv1.y <= 1.0f)
            ? uTex.sample(sTex, uv1).a : 0.0f;
        float a2 = (uv2.x >= 0.0f && uv2.x <= 1.0f && uv2.y >= 0.0f && uv2.y <= 1.0f)
            ? uTex.sample(sTex, uv2).a : 0.0f;
        float edge = clamp((1.0f - a1) * 0.70f + (1.0f - a2) * 0.30f, 0.0f, 1.0f);
        float rimLum = dot(fragColor.rgb, float3(0.299f, 0.587f, 0.114f));
        float rimScale = tierBActive ? 0.70f : 1.0f;
        float rimFactor = edge * u.uRimLight.a * rimScale * (0.55f + 0.45f * clamp(rimLum, 0.0f, 1.0f));
        fragColor.rgb += u.uRimLight.rgb * rimFactor;
        if (tierBActive)
        {
            fragColor.rgb = min(fragColor.rgb, float3(1.08f));
        }
    }

    if (max(emisTerm.r, max(emisTerm.g, emisTerm.b)) > 0.0f)
    {
        fragColor.rgb = sanitize_hdr(fragColor.rgb + emisTerm, 16.0f);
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
        // Stencil-masked directional shadow silhouette with smooth radial & tip feathering
        float ex = in.localUV.x;
        float ey = (in.localUV.y - 0.5f) * 2.0f;
        float d2 = ex * ex + ey * ey;
        if (d2 >= 1.0f)
        {
            discard_fragment();
        }
        float radialSoft = 1.0f - smoothstep(0.30f, 1.0f, d2);
        float tipFade = 1.0f - smoothstep(0.55f, 1.0f, in.localUV.y) * 0.45f;
        float alpha = sanitize_range(in.params.a * radialSoft * tipFade, 0.0f, 1.0f);
        if (alpha <= 0.002f)
        {
            discard_fragment();
        }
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
    // Frequencies are mutually incommensurate and decoupled from integer 1-tile periods.
    float p1 = wp.x * 0.85f + wp.y * 0.62f - t * 1.15f;
    float p2 = wp.x * -1.37f + wp.y * 1.93f + t * 0.92f;
    float p3 = wp.x * 3.41f - wp.y * 2.87f - t * 1.68f;
    float w1 = sin(p1);
    float w2 = sin(p2);
    float w3 = sin(p3);
    float waveH = w1 * 0.52f + w2 * 0.30f + w3 * 0.18f;
    float dHdx = cos(p1) * (0.85f * 0.52f) + cos(p2) * (-1.37f * 0.30f) + cos(p3) * (3.41f * 0.18f);
    float dHdy = cos(p1) * (0.62f * 0.52f) + cos(p2) * (1.93f * 0.30f) + cos(p3) * (-2.87f * 0.18f);
    float waveScale = max(in.params.w, 0.25f);
    float3 N = normalize(float3(-dHdx * 0.18f * waveScale, -dHdy * 0.18f * waveScale, 1.0f));
    float3 V = normalize(float3(0.0f, 0.58f, 0.81f));
    float ndotv = clamp(dot(N, V), 0.0f, 1.0f);
    float oneMinus = 1.0f - ndotv;
    float fresnelPow = oneMinus * oneMinus * oneMinus * oneMinus * oneMinus;
    float fresnel = clamp(u.uFresnelParams.x + u.uFresnelParams.y * fresnelPow, 0.0f, 1.0f);

    // Subtle animated underwater caustic web
    float causticA = sin(wp.x * 1.73f + wp.y * 1.49f + t * 1.10f) * sin(wp.x * 1.31f - wp.y * 1.87f - t * 0.95f);
    float caustic = pow(clamp(causticA * 0.5f + 0.5f, 0.0f, 1.0f), 4.0f) * 0.08f;

    // Shoreline proximity & lapping foam/ripple rings (N=v==0, E=u==1, S=v==1, W=u==0)
    float dN = (in.shoreEdges.x > 0.5f) ? in.localUV.y : 1.0f;
    float dE = (in.shoreEdges.y > 0.5f) ? (1.0f - in.localUV.x) : 1.0f;
    float dS = (in.shoreEdges.z > 0.5f) ? (1.0f - in.localUV.y) : 1.0f;
    float dW = (in.shoreEdges.w > 0.5f) ? in.localUV.x : 1.0f;
    float edgeDist = min(min(dN, dE), min(dS, dW));
    float edgeProx = clamp(1.0f - edgeDist * 3.8f, 0.0f, 1.0f);
    float shoreProx = clamp(max(edgeProx, in.params.x * 0.52f), 0.0f, 1.0f);
    float rippleWave = sin(edgeDist * 18.0f - t * 2.4f + waveH * 1.4f) * 0.5f + 0.5f;
    float shoreBand = smoothstep(0.48f, 0.96f, shoreProx);
    float rippleRings = smoothstep(0.24f, 0.88f, shoreProx) * pow(max(rippleWave, 0.0f), 3.2f) * 0.38f;
    float foamMask = clamp((shoreBand * (0.45f + 0.55f * rippleWave) + rippleRings) * u.uFoamColor.a, 0.0f, 0.55f);

    // Pinpoint sun / moon specular glints (crisp sparkles without washing out the ocean)
    float3 L = normalize(float3(u.uSunDir.x, u.uSunDir.y, max(u.uSunDir.z, 0.25f)));
    float3 H = normalize(L + V);
    float ndoth = clamp(dot(N, H), 0.0f, 1.0f);
    float specTight = pow(ndoth, 96.0f);
    float specBroad = pow(ndoth, 24.0f) * 0.04f;
    float crestSparkle = smoothstep(0.55f, 0.96f, waveH * 0.5f + 0.5f);
    float sunGlint = (specTight * (0.40f + 1.10f * crestSparkle) + specBroad)
                   * (0.25f + 0.75f * fresnel) * u.uSunGlintColor.a;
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
        float shimmer = 0.55f + 0.45f * sin(wp.y * 6.5f + wp.x * 4.2f - t * 3.2f + float(i));
        float reflStrength = (streakWidth * streakLen * (0.55f + 0.45f * fresnel) * shimmer
                            + radialFalloff * 0.25f * (0.5f + 0.5f * crestSparkle)) * lp.w * lc.a;
        lightRefl += lc.rgb * reflStrength;
    }
    addRgb += lightRefl;

    float hdrCap = max(u.uFresnelParams.z, 0.5f);
    addRgb = sanitize_hdr(addRgb, hdrCap);

    // Base water shimmer + caustic tint + shoreline foam (premultiplied alpha)
    float waveShade = 0.78f + 0.22f * waveH;
    float3 baseCol = u.uWaveTint.rgb * (waveShade + caustic) + float3(0.03f, 0.07f, 0.10f) * fresnel;
    float baseAlpha = clamp(u.uWaveTint.a * (0.55f + 0.45f * fresnel + caustic * 0.4f), 0.0f, 0.22f);
    float outAlpha = sanitize_range(clamp(baseAlpha + foamMask * 0.30f, 0.0f, 0.48f), 0.0f, 0.48f);
    float3 premulTint = baseCol * baseAlpha + u.uFoamColor.rgb * (foamMask * 0.30f);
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
        // 4: Ember - velocity-stretched incandescent spark w/ blackbody cooling ramp
        float tailProg = clamp((in.localUV.y + 1.0f) * 0.5f, 0.0f, 1.0f);
        float taper = mix(0.28f, 1.0f, tailProg);
        float dx = in.localUV.x / taper;
        float dy = (in.localUV.y - 0.18f) * ((in.localUV.y > 0.18f) ? 1.30f : 0.85f);
        float r2 = dx * dx + dy * dy;
        if (r2 >= 1.0f) { discard_fragment(); }
        float core = exp(-r2 * 14.0f);
        float trail = exp(-r2 * 4.0f) * smoothstep(1.0f, 0.08f, sqrt(r2));
        float coolT = clamp(age * 0.92f + (1.0f - tailProg) * 0.24f, 0.0f, 1.0f);
        float3 cHot = float3(1.00f, 0.96f, 0.82f);
        float3 cAmber = float3(1.00f, 0.50f, 0.10f);
        float3 cCrimson = float3(0.76f, 0.10f, 0.02f);
        float3 bb = (coolT < 0.36f) ? mix(cHot, cAmber, coolT / 0.36f)
                                    : mix(cAmber, cCrimson, (coolT - 0.36f) / 0.64f);
        float env = smoothstep(0.0f, 0.07f, age) * pow(max(1.0f - age, 0.0f), 1.30f);
        float energy = (trail * 0.68f + core * 0.96f) * env * baseA;
        float gain = max(max(rgb.r, max(rgb.g, rgb.b)), 1.0f);
        float3 linHDR = sanitize_hdr(mix(bb * gain, cHot * (gain * 1.4f), core * (1.0f - 0.55f * age)) * energy, 3.2f);
        float3 encoded = pow(max(linHDR, float3(0.0f)), float3(1.0f / 2.2f));
        return float4(sanitize_hdr(encoded, 65504.0f), 1.0f);
    }
    else if (kind < 5.5f)
    {
        // 5: SpellSpark (additive HDR, sRGB-encoded for Scene FBO)
        float r = length(float2(in.localUV.x * 1.15f, in.localUV.y));
        if (r >= 1.0f) { discard_fragment(); }
        float core = exp(-r * r * 5.2f) * smoothstep(1.0f, 0.1f, r);
        float glint = smoothstep(0.32f, 0.0f, r);
        float env = (1.0f - age) * (1.0f - 0.35f * age);
        float energy = (core * 0.65f + glint * 0.80f) * env * baseA;
        float3 linHDR = sanitize_hdr(rgb * energy + float3(glint * 0.25f * env * baseA), 3.2f);
        float3 encoded = pow(max(linHDR, float3(0.0f)), float3(1.0f / 2.2f));
        return float4(sanitize_hdr(encoded, 65504.0f), 1.0f);
    }
    else if (kind < 6.5f)
    {
        // 6: HeatSmoke - silky curling warm smoke/heat wisp (alpha batch)
        float r = length(in.localUV);
        if (r >= 1.0f) { discard_fragment(); }
        float lobe1 = sin(in.localUV.x * 3.1f + in.localUV.y * 2.3f) *
                      cos(in.localUV.y * 2.6f - in.localUV.x * 1.9f + age * 2.2f);
        float lobe2 = sin(in.localUV.x * 5.0f - in.localUV.y * 4.2f);
        float wisp = clamp(0.62f + 0.25f * lobe1 + 0.13f * lobe2, 0.15f, 1.0f);
        float radial = pow(max(0.0f, 1.0f - r * r), 2.15f);
        float env = smoothstep(0.0f, 0.24f, age) * smoothstep(1.0f, 0.50f, age);
        alpha = radial * wisp * env * baseA;
    }
    else if (kind < 7.5f)
    {
        // 7: LanternMoth - crisp nocturnal lantern moth w/ fluttering dual wing silhouette
        float r2 = dot(in.localUV, in.localUV);
        if (r2 >= 1.15f) { discard_fragment(); }
        float env = smoothstep(0.0f, 0.16f, age) * smoothstep(1.0f, 0.78f, age);
        float body = smoothstep(1.0f, 0.15f, length(float2(in.localUV.x * 4.4f, in.localUV.y * 1.95f)));
        float2 wp = float2((abs(in.localUV.x) - 0.34f) / 0.46f, (in.localUV.y + 0.06f) * 1.55f);
        float wings = smoothstep(1.0f, 0.18f, length(wp)) * 0.88f;
        float glint = exp(-r2 * 8.5f) * 0.26f;
        float shape = clamp(max(body, wings) + glint, 0.0f, 1.0f);
        float3 mothCol = mix(rgb, float3(1.18f, 1.04f, 0.80f) * 1.35f, body * 0.60f);
        float3 linHDR = sanitize_hdr(mothCol * shape * env * baseA, 2.8f);
        float3 encoded = pow(max(linHDR, float3(0.0f)), float3(1.0f / 2.2f));
        return float4(sanitize_hdr(encoded, 65504.0f), 1.0f);
    }
    else if (kind < 8.5f)
    {
        // 8: CandleShimmer - serene tiny warm micro-mote right at candle wick
        float r2 = dot(in.localUV, in.localUV);
        if (r2 >= 1.0f) { discard_fragment(); }
        float core = exp(-r2 * 11.0f);
        float halo = exp(-r2 * 4.5f) * smoothstep(1.0f, 0.15f, sqrt(r2)) * 0.42f;
        float env = smoothstep(0.0f, 0.20f, age) * smoothstep(1.0f, 0.65f, age);
        float3 linHDR = sanitize_hdr(rgb * (core * 0.85f + halo) * env * baseA, 2.4f);
        float3 encoded = pow(max(linHDR, float3(0.0f)), float3(1.0f / 2.2f));
        return float4(sanitize_hdr(encoded, 65504.0f), 1.0f);
    }
    else
    {
        // 9: ArcaneMote - crisp 4-point diamond/star spectral moongate/field mote
        float r2 = dot(in.localUV, in.localUV);
        if (r2 >= 1.0f) { discard_fragment(); }
        float starD = pow(abs(in.localUV.x), 0.72f) + pow(abs(in.localUV.y), 0.72f);
        float star = exp(-starD * 3.8f);
        float core = exp(-r2 * 14.0f);
        float halo = exp(-r2 * 4.5f) * smoothstep(1.0f, 0.15f, sqrt(r2)) * 0.35f;
        float env = smoothstep(0.0f, 0.14f, age) * (1.0f - age * age);
        float energy = clamp(star * 0.78f + core * 0.85f + halo, 0.0f, 1.0f) * env * baseA;
        float3 linHDR = sanitize_hdr(mix(rgb, rgb * 1.45f + float3(0.30f), core * 0.65f) * energy, 3.2f);
        float3 encoded = pow(max(linHDR, float3(0.0f)), float3(1.0f / 2.2f));
        return float4(sanitize_hdr(encoded, 65504.0f), 1.0f);
    }

    if (alpha <= 0.002f)
    {
        discard_fragment();
    }
    return float4(sanitize_hdr(rgb, 65504.0f), sanitize_range(alpha, 0.0f, 1.0f));
}
