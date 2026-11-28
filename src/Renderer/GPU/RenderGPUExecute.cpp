// SPDX-License-Identifier: AGPL-3.0-or-later

#include "RenderGPUExecute.h"
#include "RenderGPUDevice.h"
#include "HD2DGpuPipelines.h"
#include "../RenderAPI.h"
#define RENDERER_INTERNAL
#include "../RenderInternal.h"
#include "../HD2DPassHost.h"
#include "../HD2DShadows.h"
#include <external/gfx/gfx.h>
#include <external/gfx/hd2d_upscale.h>
#include <common/logging/logging.h>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/ext/matrix_clip_space.hpp>

#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_video.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace {

static const double kPi = 3.14159265358979323846264338327950288;

// ---------------------------------------------------------------------------
// MSL Classic / Unified 2D+2DArray Shaders (1:1 parity with shaderbuilder.c)
// ---------------------------------------------------------------------------
static const char kClassicMslVertex[] = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VSIn {
    float3 inPos    [[attribute(0)]];
    float2 inUV     [[attribute(1)]];
    float4 inColor  [[attribute(2)]];
    float3 inNormal [[attribute(3)]];
    float  inLayer  [[attribute(4)]];
};

struct VSOut {
    float4 position [[position]];
    float2 uv;
    float4 color;
    float3 normal;
    float  layer;
};

struct VertexUniforms {
    float4x4 uProjectionView;
    float4x4 uModel;
};

vertex VSOut vs_main(
    VSIn in [[stage_in]],
    constant VertexUniforms &u [[buffer(0)]])
{
    VSOut out;
    out.uv = in.inUV;
    out.color = in.inColor;
    out.normal = in.inNormal;
    out.layer = in.inLayer;
    out.position = u.uProjectionView * u.uModel * float4(in.inPos, 1.0);
    return out;
}
)MSL";

static const char kClassicMslFragment[] = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VSOut {
    float4 position [[position]];
    float2 uv;
    float4 color;
    float3 normal;
    float  layer;
};

struct FragmentUniforms {
    float4 colors[32];
    float2 uViewport;
    float  uAlphaRef;
    int    uAlphaTestEnabled;
    float4 uCircleTransAndMode; // xyz = uCircleTrans, w = float(drawMode)
    float4 uSunDir;             // xyz = uSunDir
    float4 uRimLight;           // xyzw = uRimLight
};

static inline float4 sampleTex(
    texture2d<float> uTex,
    sampler sTex,
    texture2d_array<float> uTexArray,
    sampler sTexArray,
    float2 uv,
    float layer)
{
    if (layer >= 0.0)
    {
        return uTexArray.sample(sTexArray, uv, uint(max(layer + 0.5, 0.0)));
    }
    return uTex.sample(sTex, uv);
}

fragment float4 fs_main(
    VSOut in [[stage_in]],
    constant FragmentUniforms &u [[buffer(0)]],
    texture2d<float> uTex [[texture(0)]],
    sampler sTex [[sampler(0)]],
    texture2d_array<float> uTexArray [[texture(1)]],
    sampler sTexArray [[sampler(1)]])
{
    float4 textureColor = sampleTex(uTex, sTex, uTexArray, sTexArray, in.uv, in.layer);
    if (u.uAlphaTestEnabled != 0 && textureColor.a <= u.uAlphaRef)
    {
        discard_fragment();
    }

    int drawMode = int(u.uCircleTransAndMode.w + (u.uCircleTransAndMode.w >= 0.0 ? 0.5 : -0.5));
    int baseMode = drawMode;
    float checkTrans = 0.0;
    if (drawMode >= 100)
    {
        checkTrans = 1.0;
        baseMode = drawMode - 100;
    }

    float4 fragColor;
    if (textureColor.a != 0.0)
    {
        if (baseMode == 6 || baseMode == 7)
        {
            float3 sunVec = u.uSunDir.xyz;
            float sunLen = length(sunVec);
            float3 lightDir = (sunLen > 0.0001) ? (sunVec / sunLen) : normalize(float3(-1.0, -1.0, 0.5));
            float3 nrm = normalize(in.normal);
            float light = max(dot(nrm, lightDir) + 0.5, 0.0);

            if (baseMode == 7)
            {
                int index = clamp(int(textureColor.r * 31.875), 0, 31);
                fragColor = (float4(u.colors[index].rgb, textureColor.a) * in.color) * light;
            }
            else
            {
                fragColor = (textureColor * in.color) * light;
            }
        }
        else if (baseMode == 1 || (baseMode == 2 && textureColor.r == textureColor.g && textureColor.r == textureColor.b))
        {
            int index = clamp(int(textureColor.r * 31.875), 0, 31);
            fragColor = float4(u.colors[index].rgb, textureColor.a) * in.color;
        }
        else if (baseMode == 4 || (baseMode == 3 && textureColor.r > 0.04))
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
                    red = 0.6;
                }
                else
                {
                    red *= 0.5;
                }
            }
            else
            {
                red *= 1.5;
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

    if (u.uRimLight.a > 0.001 && (baseMode == 0 || baseMode == 1 || baseMode == 2) && textureColor.a > 0.5)
    {
        float2 texSize = (in.layer >= 0.0)
            ? float2(float(uTexArray.get_width()), float(uTexArray.get_height()))
            : float2(float(uTex.get_width()), float(uTex.get_height()));
        float2 texel = 1.0 / max(texSize, float2(1.0));
        float uvDx = dfdx(in.uv.x);
        float flipX = (abs(uvDx) > 1e-6) ? sign(uvDx) : 1.0;
        float2 sun2d = float2(u.uSunDir.x * flipX, -u.uSunDir.z);
        float sLen = length(sun2d);
        float2 rimStep = ((sLen > 0.001) ? (sun2d / sLen) : float2(-0.7071, -0.7071)) * texel;
        float2 uv1 = in.uv + rimStep;
        float2 uv2 = in.uv + float2(0.0, -texel.y);
        float a1 = (uv1.x >= 0.0 && uv1.x <= 1.0 && uv1.y >= 0.0 && uv1.y <= 1.0)
            ? sampleTex(uTex, sTex, uTexArray, sTexArray, uv1, in.layer).a : 0.0;
        float a2 = (uv2.x >= 0.0 && uv2.x <= 1.0 && uv2.y >= 0.0 && uv2.y <= 1.0)
            ? sampleTex(uTex, sTex, uTexArray, sTexArray, uv2, in.layer).a : 0.0;
        float edge = clamp((1.0 - a1) * 0.70 + (1.0 - a2) * 0.30, 0.0, 1.0);
        float rimLum = dot(fragColor.rgb, float3(0.299, 0.587, 0.114));
        float rimFactor = edge * u.uRimLight.a * (0.55 + 0.45 * clamp(rimLum, 0.0, 1.0));
        fragColor.rgb += u.uRimLight.rgb * rimFactor;
    }

    if (checkTrans > 0.0)
    {
        float2 fc = in.position.xy - u.uViewport;
        float d = distance(fc, u.uCircleTransAndMode.xy);
        if (u.uCircleTransAndMode.z <= 0.0 || d >= u.uCircleTransAndMode.z)
        {
            fragColor.a = 1.0;
        }
        else
        {
            const float FADE_START = 0.9;
            float t = clamp((d / u.uCircleTransAndMode.z - FADE_START) / (1.0 - FADE_START), 0.0, 1.0);
            float fade = t * t * (3.0 - 2.0 * t);
            fragColor.a = mix(fragColor.a, 1.0, fade);
        }
    }

    return fragColor;
}
)MSL";

// ---------------------------------------------------------------------------
// Uniform structs (16-byte aligned matching MSL above)
// ---------------------------------------------------------------------------
struct GPUVertexUniforms
{
    float projectionView[16];
    float model[16];
};

struct GPUFragmentUniforms
{
    float colors[32][4];
    float viewport[2];
    float alphaRef;
    int32_t alphaTestEnabled;
    float circleTransAndMode[4];
    float sunDir[4];
    float rimLight[4];
};

// ---------------------------------------------------------------------------
// Pipeline key & cache
// ---------------------------------------------------------------------------
struct PipelineKey
{
    uint8_t colorFormat = 0;
    uint8_t hasDepthStencil = 0;
    uint8_t primitiveType = 0;
    uint8_t blendEnabled = 0;
    uint8_t blendSrc = 0;
    uint8_t blendDst = 0;
    uint8_t blendEq = 0;
    uint8_t depthEnabled = 0;
    uint8_t depthWrite = 1;
    uint8_t depthFunc = 0;
    uint8_t stencilEnabled = 0;
    uint8_t stencilFunc = 0;
    uint8_t stencilFail = 0;
    uint8_t stencilDepthFail = 0;
    uint8_t stencilPass = 0;
    uint8_t stencilMask = 0xFF;
    uint8_t colorMask = ColorMask::ColorMask_All;
    uint8_t padding = 0;

    bool operator==(const PipelineKey &other) const
    {
        return memcmp(this, &other, sizeof(PipelineKey)) == 0;
    }
};

struct PipelineKeyHash
{
    size_t operator()(const PipelineKey &k) const
    {
        const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&k);
        size_t h = 2166136261u;
        for (size_t i = 0; i < sizeof(PipelineKey); ++i)
        {
            h ^= size_t(bytes[i]);
            h *= 16777619u;
        }
        return h;
    }
};

static SDL_GPUBlendFactor MapBlendFactor(BlendFactor f)
{
    switch (f)
    {
        case BlendFactor::BlendFactor_Zero:
            return SDL_GPU_BLENDFACTOR_ZERO;
        case BlendFactor::BlendFactor_One:
            return SDL_GPU_BLENDFACTOR_ONE;
        case BlendFactor::BlendFactor_OneMinusSrcAlpha:
            return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        case BlendFactor::BlendFactor_OneMinusSrcColor:
            return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
        case BlendFactor::BlendFactor_SrcColor:
            return SDL_GPU_BLENDFACTOR_SRC_COLOR;
        case BlendFactor::BlendFactor_SrcAlpha:
            return SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        case BlendFactor::BlendFactor_DstColor:
            return SDL_GPU_BLENDFACTOR_DST_COLOR;
        default:
            return SDL_GPU_BLENDFACTOR_ONE;
    }
}

static SDL_GPUBlendOp MapBlendOp(BlendEquation eq)
{
    switch (eq)
    {
        case BlendEquation::BlendEquation_ReverseSubtract:
            return SDL_GPU_BLENDOP_REVERSE_SUBTRACT;
        case BlendEquation::BlendEquation_Add:
        default:
            return SDL_GPU_BLENDOP_ADD;
    }
}

static SDL_GPUCompareOp MapDepthFunc(DepthFunc f)
{
    switch (f)
    {
        case DepthFunc::DepthFunc_NeverPass:
            return SDL_GPU_COMPAREOP_NEVER;
        case DepthFunc::DepthFunc_AlwaysPass:
            return SDL_GPU_COMPAREOP_ALWAYS;
        case DepthFunc::DepthFunc_Equal:
            return SDL_GPU_COMPAREOP_EQUAL;
        case DepthFunc::DepthFunc_Different:
            return SDL_GPU_COMPAREOP_NOT_EQUAL;
        case DepthFunc::DepthFunc_Less:
            return SDL_GPU_COMPAREOP_LESS;
        case DepthFunc::DepthFunc_LessOrEqual:
            return SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
        case DepthFunc::DepthFunc_Greater:
            return SDL_GPU_COMPAREOP_GREATER;
        case DepthFunc::DepthFunc_GreaterOrEqual:
            return SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
        default:
            return SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
    }
}

static SDL_GPUCompareOp MapStencilFunc(StencilFunc f)
{
    switch (f)
    {
        case StencilFunc::StencilFunc_NeverPass:
            return SDL_GPU_COMPAREOP_NEVER;
        case StencilFunc::StencilFunc_AlwaysPass:
            return SDL_GPU_COMPAREOP_ALWAYS;
        case StencilFunc::StencilFunc_Less:
            return SDL_GPU_COMPAREOP_LESS;
        case StencilFunc::StencilFunc_LessOrEqual:
            return SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
        case StencilFunc::StencilFunc_Greater:
            return SDL_GPU_COMPAREOP_GREATER;
        case StencilFunc::StencilFunc_GreaterOrEqual:
            return SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
        case StencilFunc::StencilFunc_Equal:
            return SDL_GPU_COMPAREOP_EQUAL;
        case StencilFunc::StencilFunc_Different:
            return SDL_GPU_COMPAREOP_NOT_EQUAL;
        default:
            return SDL_GPU_COMPAREOP_ALWAYS;
    }
}

static SDL_GPUStencilOp MapStencilOp(StencilOp op)
{
    switch (op)
    {
        case StencilOp::StencilOp_Keep:
            return SDL_GPU_STENCILOP_KEEP;
        case StencilOp::StencilOp_Zero:
            return SDL_GPU_STENCILOP_ZERO;
        case StencilOp::StencilOp_Replace:
            return SDL_GPU_STENCILOP_REPLACE;
        case StencilOp::StencilOp_IncrementClamp:
            return SDL_GPU_STENCILOP_INCREMENT_AND_CLAMP;
        case StencilOp::StencilOp_IncrementWrap:
            return SDL_GPU_STENCILOP_INCREMENT_AND_WRAP;
        case StencilOp::StencilOp_DecrementClamp:
            return SDL_GPU_STENCILOP_DECREMENT_AND_CLAMP;
        case StencilOp::StencilOp_DecrementWrap:
            return SDL_GPU_STENCILOP_DECREMENT_AND_WRAP;
        case StencilOp::StencilOp_Invert:
            return SDL_GPU_STENCILOP_INVERT;
        default:
            return SDL_GPU_STENCILOP_KEEP;
    }
}

static SDL_GPUColorComponentFlags MapColorMask(ColorMask mask)
{
    SDL_GPUColorComponentFlags out = 0;
    if ((mask & ColorMask::ColorMask_Red) != 0)
    {
        out |= SDL_GPU_COLORCOMPONENT_R;
    }
    if ((mask & ColorMask::ColorMask_Green) != 0)
    {
        out |= SDL_GPU_COLORCOMPONENT_G;
    }
    if ((mask & ColorMask::ColorMask_Blue) != 0)
    {
        out |= SDL_GPU_COLORCOMPONENT_B;
    }
    if ((mask & ColorMask::ColorMask_Alpha) != 0)
    {
        out |= SDL_GPU_COLORCOMPONENT_A;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Recorded GPU draw & pass batches built on CPU before Phase 1 copy pass
// ---------------------------------------------------------------------------
struct GPUDrawBatch
{
    PipelineKey pipelineKey;
    texture_handle_t tex2D = RENDER_TEXTUREHANDLE_INVALID;
    texture_handle_t texArray = RENDER_TEXTUREHANDLE_INVALID;
    bool useArray = false;
    uint8_t wrapMode = 0; // bit 0 = repeat U, bit 1 = repeat V (standalone 2D only)
    uint8_t stencilRef = 0;
    SDL_GPUViewport viewport = {};
    bool scissorEnabled = false;
    SDL_Rect scissor = {};
    GPUVertexUniforms vUniforms = {};
    GPUFragmentUniforms fUniforms = {};
    uint32_t firstVertex = 0;
    uint32_t vertexCount = 0;
    uint32_t mergedQuads = 0;

    // Fast-path merge & submission dedup generation tags
    uint32_t vpVersion = 0;
    uint32_t scissorVersion = 0;
    uint32_t projVersion = 0;
    uint32_t fragBaseVersion = 0;
    uint32_t paletteVersion = 0;
    uint32_t vUniformId = 0;
    uint32_t fUniformId = 0;
    bool isIdentityModel = true;
    bool hasMaterialArrays = false;
};

static inline bool DrawModeUsesPalette(int drawMode)
{
    const int baseMode = (drawMode >= 100) ? (drawMode - 100) : drawMode;
    return (baseMode == 1 || baseMode == 2 || baseMode == 3 || baseMode == 4 || baseMode == 7);
}

enum class GPUPassAction : uint8_t
{
    Draws = 0,
    HD2D_Pass1b = 1,
    HD2D_LightPass = 2,
    HD2D_Particles = 3,
    HD2D_Composite = 4,
};

struct GPUPassRecord
{
    GPUPassAction action = GPUPassAction::Draws;
    framebuffer_handle_t framebuffer = RENDER_FRAMEBUFFER_INVALID; // INVALID or 0 = swapchain
    bool clearColor = false;
    bool clearDepth = false;
    bool clearStencil = false;
    float clearRGBA[4] = { 0.f, 0.f, 0.f, 1.f };
    uint32_t firstBatch = 0;
    uint32_t batchCount = 0;
};

struct GPUExecState
{
    bool initialized = false;
    bool framePresented = false;
    bool hasPendingFrame = false;
    bool worldUsesMetallib = false;
    uint32_t worldSamplerCount = 2;
    uint32_t pendingSwapW = 0;
    uint32_t pendingSwapH = 0;
    HD2DGpuSceneContext compositeCtx = {};

    SDL_GPUShader *vsClassic = nullptr;
    SDL_GPUShader *fsClassic = nullptr;
    std::unordered_map<PipelineKey, SDL_GPUGraphicsPipeline *, PipelineKeyHash> pipelines;

    // Reusable per-frame staging arrays (zero heap churn after warm-up)
    std::vector<GenericVertex> vertices;
    std::vector<GPUDrawBatch> batches;
    std::vector<GPUPassRecord> passes;
};

static GPUExecState s_exec;

static SDL_GPUGraphicsPipeline *GetOrCreatePipeline(const PipelineKey &key)
{
    auto it = s_exec.pipelines.find(key);
    if (it != s_exec.pipelines.end())
    {
        return it->second;
    }

    SDL_GPUDevice *device = RenderGPUDevice_GetDevice();
    if (device == nullptr || s_exec.vsClassic == nullptr || s_exec.fsClassic == nullptr)
    {
        return nullptr;
    }

    SDL_GPUVertexBufferDescription vbDesc = {};
    vbDesc.slot = 0;
    vbDesc.pitch = sizeof(GenericVertex);
    vbDesc.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
    vbDesc.instance_step_rate = 0;

    SDL_GPUVertexAttribute attrs[5] = {};
    attrs[0].location = 0;
    attrs[0].buffer_slot = 0;
    attrs[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3;
    attrs[0].offset = uint32_t(OFFSETOF(GenericVertex, pos));

    attrs[1].location = 1;
    attrs[1].buffer_slot = 0;
    attrs[1].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
    attrs[1].offset = uint32_t(OFFSETOF(GenericVertex, uv));

    attrs[2].location = 2;
    attrs[2].buffer_slot = 0;
    attrs[2].format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM;
    attrs[2].offset = uint32_t(OFFSETOF(GenericVertex, col));

    attrs[3].location = 3;
    attrs[3].buffer_slot = 0;
    attrs[3].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3;
    attrs[3].offset = uint32_t(OFFSETOF(GenericVertex, normal));

    attrs[4].location = 4;
    attrs[4].buffer_slot = 0;
    attrs[4].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT;
    attrs[4].offset = uint32_t(OFFSETOF(GenericVertex, layer));

    SDL_GPUColorTargetDescription colorDesc = {};
    colorDesc.format = SDL_GPUTextureFormat(key.colorFormat);
    colorDesc.blend_state.enable_blend = (key.blendEnabled != 0);
    if (key.blendEnabled != 0)
    {
        const SDL_GPUBlendFactor srcF = MapBlendFactor(BlendFactor(key.blendSrc));
        const SDL_GPUBlendFactor dstF = MapBlendFactor(BlendFactor(key.blendDst));
        const SDL_GPUBlendOp op = MapBlendOp(BlendEquation(key.blendEq));
        colorDesc.blend_state.src_color_blendfactor = srcF;
        colorDesc.blend_state.dst_color_blendfactor = dstF;
        colorDesc.blend_state.color_blend_op = op;
        colorDesc.blend_state.src_alpha_blendfactor = srcF;
        colorDesc.blend_state.dst_alpha_blendfactor = dstF;
        colorDesc.blend_state.alpha_blend_op = op;
    }
    else
    {
        colorDesc.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        colorDesc.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        colorDesc.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
        colorDesc.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        colorDesc.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        colorDesc.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    }
    colorDesc.blend_state.enable_color_write_mask = (key.colorMask != ColorMask::ColorMask_All);
    colorDesc.blend_state.color_write_mask = MapColorMask(ColorMask(key.colorMask));

    SDL_GPUGraphicsPipelineCreateInfo pipInfo = {};
    pipInfo.vertex_shader = s_exec.vsClassic;
    pipInfo.fragment_shader = s_exec.fsClassic;
    pipInfo.vertex_input_state.vertex_buffer_descriptions = &vbDesc;
    pipInfo.vertex_input_state.num_vertex_buffers = 1;
    pipInfo.vertex_input_state.vertex_attributes = attrs;
    pipInfo.vertex_input_state.num_vertex_attributes = 5;
    pipInfo.primitive_type = SDL_GPUPrimitiveType(key.primitiveType);

    pipInfo.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    pipInfo.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    pipInfo.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    pipInfo.rasterizer_state.enable_depth_clip = true;

    pipInfo.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;

    pipInfo.depth_stencil_state.enable_depth_test =
        (key.hasDepthStencil != 0 && key.depthEnabled != 0);
    pipInfo.depth_stencil_state.enable_depth_write =
        (key.hasDepthStencil != 0 && key.depthEnabled != 0 && key.depthWrite != 0);
    pipInfo.depth_stencil_state.compare_op = MapDepthFunc(DepthFunc(key.depthFunc));
    pipInfo.depth_stencil_state.enable_stencil_test =
        (key.hasDepthStencil != 0 && key.stencilEnabled != 0);
    pipInfo.depth_stencil_state.compare_mask = key.stencilMask;
    pipInfo.depth_stencil_state.write_mask = key.stencilMask;

    SDL_GPUStencilOpState stState = {};
    stState.fail_op = MapStencilOp(StencilOp(key.stencilFail));
    stState.depth_fail_op = MapStencilOp(StencilOp(key.stencilDepthFail));
    stState.pass_op = MapStencilOp(StencilOp(key.stencilPass));
    stState.compare_op = MapStencilFunc(StencilFunc(key.stencilFunc));
    pipInfo.depth_stencil_state.front_stencil_state = stState;
    pipInfo.depth_stencil_state.back_stencil_state = stState;

    pipInfo.target_info.color_target_descriptions = &colorDesc;
    pipInfo.target_info.num_color_targets = 1;
    pipInfo.target_info.has_depth_stencil_target = (key.hasDepthStencil != 0);
    pipInfo.target_info.depth_stencil_format =
        (key.hasDepthStencil != 0) ? RenderGPUDevice_GetDepthStencilFormat()
                                   : SDL_GPU_TEXTUREFORMAT_INVALID;

    SDL_GPUGraphicsPipeline *pip = SDL_CreateGPUGraphicsPipeline(device, &pipInfo);
    if (pip == nullptr)
    {
        Error(Renderer, "SDL_GPU: SDL_CreateGPUGraphicsPipeline failed: %s", SDL_GetError());
        return nullptr;
    }

    s_exec.pipelines.emplace(key, pip);
    return pip;
}

static uint32_t PackColorRGBA8(const float4 &colRef)
{
    const auto clampByte = [](float c) -> uint32_t {
        if (c <= 0.0f)
        {
            return 0u;
        }
        if (c >= 1.0f)
        {
            return 255u;
        }
        return uint32_t(c * 255.0f);
    };
    return (clampByte(colRef[0]) << 0u) | (clampByte(colRef[1]) << 8u) |
           (clampByte(colRef[2]) << 16u) | (clampByte(colRef[3]) << 24u);
}

// ---------------------------------------------------------------------------
// CPU-side command stream parser -> merged GPUPassRecord + GPUDrawBatch list
// ---------------------------------------------------------------------------
struct ReplayCursor
{
    RenderState state;
    bool depthWriteEnabled = true;
    uint32_t swapchainW = 1;
    uint32_t swapchainH = 1;
    float defaultPixelScale = 1.0f;

    // Current target metadata
    framebuffer_handle_t activeFb = RENDER_FRAMEBUFFER_INVALID;
    SDL_GPUTextureFormat activeColorFormat = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    bool activeHasDepthStencil = true;
    uint32_t activeTargetW = 1;
    uint32_t activeTargetH = 1;

    // Current viewport & projection (Metal ZO NDC)
    SDL_GPUViewport viewport = { 0.f, 0.f, 1.f, 1.f, 0.f, 1.f };
    glm::mat4 projection = glm::mat4(1.0f);
    bool scissorEnabled = false;
    SDL_Rect scissor = { 0, 0, 1, 1 };

    // MOD-018: SmoothCamera sub-pixel offset staged via MOD018_Pass1bCamFrac for Pass 1b.
    float pass1bCamFracX = 0.0f;
    float pass1bCamFracY = 0.0f;

    // Cached palette in float4[32] form
    float palette4[32][4] = {};

    // Current open pass index (-1 if none)
    int currentPassIdx = -1;

    // Monotonic state versions & caches so hot-path AppendDraw merges with pure
    // integer compares instead of 736-byte memcpy+memcmp per sprite draw.
    uint32_t vpVersion = 1u;
    uint32_t scissorVersion = 1u;
    uint32_t projVersion = 1u;
    uint32_t fragBaseVersion = 1u;
    uint32_t paletteVersion = 1u;
    uint32_t nextUniformId = 1u;
    uint32_t lastVUniformId = 0u;
    uint32_t lastVProjVersion = 0u;
    bool lastVIsIdentity = false;
    uint32_t lastFUniformId = 0u;
    uint32_t lastFFragBaseVersion = 0u;
    uint32_t lastFPaletteVersion = 0u;
    bool lastFHasMaterialArrays = false;

    float cachedSun[3] = { -1.0f, -1.0f, 0.5f };
    float cachedRim[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    bool sunRimDirty = true;

    texture_handle_t cachedMatTexArray = RENDER_TEXTUREHANDLE_INVALID;
    bool cachedMatHasArrays = false;
    bool cachedMatValid = false;

    void RefreshTargetInfo()
    {
        RenderGPUFramebufferInfo fbInfo = {};
        if (activeFb != RENDER_FRAMEBUFFER_INVALID && activeFb != 0u &&
            RenderGPUDevice_GetFramebufferInfo(activeFb, &fbInfo))
        {
            activeColorFormat = fbInfo.colorFormat;
            activeHasDepthStencil = fbInfo.hasDepthStencil;
            activeTargetW = fbInfo.width;
            activeTargetH = fbInfo.height;
            state.pixelScale = 1.0f;
        }
        else
        {
            activeFb = RENDER_FRAMEBUFFER_INVALID;
            activeColorFormat = RenderGPUDevice_GetSwapchainFormat();
            activeHasDepthStencil = (RenderGPUDevice_GetSwapchainDepthStencilTexture() != nullptr);
            activeTargetW = swapchainW;
            activeTargetH = swapchainH;
            state.pixelScale = defaultPixelScale;
        }
    }

    void EnsurePass(bool wantClearColor, bool wantClearDepth, bool wantClearStencil)
    {
        if (currentPassIdx >= 0)
        {
            GPUPassRecord &p = s_exec.passes[size_t(currentPassIdx)];
            if (p.action == GPUPassAction::Draws && p.framebuffer == activeFb)
            {
                if (!wantClearColor && !wantClearDepth && !wantClearStencil)
                {
                    return;
                }
                if (p.batchCount == 0u)
                {
                    // Merge clear into empty open pass for same target
                    p.clearColor = p.clearColor || wantClearColor;
                    p.clearDepth = p.clearDepth || wantClearDepth;
                    p.clearStencil = p.clearStencil || wantClearStencil;
                    p.clearRGBA[0] = state.clearColor[0];
                    p.clearRGBA[1] = state.clearColor[1];
                    p.clearRGBA[2] = state.clearColor[2];
                    p.clearRGBA[3] = state.clearColor[3];
                    return;
                }
            }
        }

        GPUPassRecord rec = {};
        rec.action = GPUPassAction::Draws;
        rec.framebuffer = activeFb;
        rec.clearColor = wantClearColor;
        rec.clearDepth = wantClearDepth;
        rec.clearStencil = wantClearStencil;
        rec.clearRGBA[0] = state.clearColor[0];
        rec.clearRGBA[1] = state.clearColor[1];
        rec.clearRGBA[2] = state.clearColor[2];
        rec.clearRGBA[3] = state.clearColor[3];
        rec.firstBatch = uint32_t(s_exec.batches.size());
        rec.batchCount = 0;
        currentPassIdx = int(s_exec.passes.size());
        s_exec.passes.push_back(rec);
    }

    void UpdateViewParams(const SetViewParamsCmd &cmd)
    {
        const float ps = hd2d_pixel_scale_clamp(state.pixelScale);
        const int right = cmd.scene_x + cmd.scene_width;
        const int bottom = cmd.window_height - (cmd.scene_y + cmd.scene_height);

        state.viewport.left = cmd.scene_x;
        state.viewport.right = right;
        state.viewport.bottom = bottom;
        state.viewport.top = cmd.scene_y;
        state.viewport.nearZ = cmd.camera_nearZ;
        state.viewport.farZ = cmd.camera_farZ;
        state.viewport.sceneHeight = cmd.scene_height;
        state.viewport.scale = (cmd.scene_scale != 0.0f) ? cmd.scene_scale : 1.0f;
        state.viewport.proj_flipped_y = cmd.proj_flipped_y;

        const float scale = state.viewport.scale;
        const float scaledRight = float(right) * scale;
        const float scaledLeft = float(cmd.scene_x) * scale - (scaledRight - float(right));
        const float scaledBottom = float(cmd.scene_y + cmd.scene_height) * scale;
        const float scaledTop =
            float(cmd.scene_y) * scale - (scaledBottom - float(cmd.scene_y + cmd.scene_height));

        // Metal / SDL_GPU textures and viewports are top-left origin (+Y down).
        // Unlike OpenGL FBOs, offscreen targets do NOT require flipping Y!
        projection = glm::orthoZO(
            scaledLeft,
            scaledRight,
            scaledBottom,
            scaledTop,
            float(cmd.camera_nearZ),
            float(cmd.camera_farZ));

        int physVp[4] = { 0, 0, 0, 0 };
        hd2d_pixel_scale_rect(cmd.scene_x, cmd.scene_y, cmd.scene_width, cmd.scene_height, ps, physVp);
        viewport.x = float(physVp[0]);
        viewport.y = float(physVp[1]);
        viewport.w = float(physVp[2] > 0 ? physVp[2] : 1);
        viewport.h = float(physVp[3] > 0 ? physVp[3] : 1);
        viewport.min_depth = 0.0f;
        viewport.max_depth = 1.0f;

        state.viewportUniform[0] = viewport.x;
        state.viewportUniform[1] = viewport.y;
        projVersion++;
        vpVersion++;
        fragBaseVersion++;
    }

    void UpdateScissor(bool enabled, int x, int y, uint32_t w, uint32_t h)
    {
        scissorVersion++;
        scissorEnabled = enabled;
        state.scissor.enabled = enabled;
        state.scissor.x = x;
        state.scissor.y = y;
        state.scissor.width = w;
        state.scissor.height = h;
        if (!enabled)
        {
            scissor = { 0, 0, int(activeTargetW), int(activeTargetH) };
            return;
        }

        const float ps = hd2d_pixel_scale_clamp(state.pixelScale);
        int physSc[4] = { 0, 0, 0, 0 };
        hd2d_pixel_scale_rect(x, y, int(w), int(h), ps, physSc);
        int sx = physSc[0];
        int sy = physSc[1];
        int sw = physSc[2];
        int sh = physSc[3];

        // Clamp strictly to active target bounds for Metal validation safety.
        if (sx < 0)
        {
            sw += sx;
            sx = 0;
        }
        if (sy < 0)
        {
            sh += sy;
            sy = 0;
        }
        if (sx >= int(activeTargetW) || sy >= int(activeTargetH) || sw <= 0 || sh <= 0)
        {
            scissor = { 0, 0, 0, 0 };
            return;
        }
        if (sx + sw > int(activeTargetW))
        {
            sw = int(activeTargetW) - sx;
        }
        if (sy + sh > int(activeTargetH))
        {
            sh = int(activeTargetH) - sy;
        }
        scissor = { sx, sy, sw > 0 ? sw : 0, sh > 0 ? sh : 0 };
    }

    PipelineKey BuildPipelineKey(SDL_GPUPrimitiveType primType) const
    {
        PipelineKey k = {};
        k.colorFormat = uint8_t(activeColorFormat);
        k.hasDepthStencil = activeHasDepthStencil ? 1u : 0u;
        k.primitiveType = uint8_t(primType);
        k.blendEnabled = state.blend.enabled ? 1u : 0u;
        k.blendSrc = state.blend.enabled ? uint8_t(state.blend.src) : 0u;
        k.blendDst = state.blend.enabled ? uint8_t(state.blend.dst) : 0u;
        k.blendEq = state.blend.enabled ? uint8_t(state.blend.equation) : 0u;
        k.depthEnabled = (activeHasDepthStencil && state.depth.enabled) ? 1u : 0u;
        k.depthWrite = (activeHasDepthStencil && state.depth.enabled && depthWriteEnabled) ? 1u : 0u;
        k.depthFunc = (k.depthEnabled != 0u) ? uint8_t(state.depth.func)
                                             : uint8_t(DepthFunc::DepthFunc_AlwaysPass);
        k.stencilEnabled = (activeHasDepthStencil && state.stencil.enabled) ? 1u : 0u;
        k.stencilFunc = (k.stencilEnabled != 0u) ? uint8_t(state.stencil.func)
                                                 : uint8_t(StencilFunc::StencilFunc_AlwaysPass);
        k.stencilFail = (k.stencilEnabled != 0u) ? uint8_t(state.stencil.stencilFail)
                                                 : uint8_t(StencilOp::StencilOp_Keep);
        k.stencilDepthFail = (k.stencilEnabled != 0u) ? uint8_t(state.stencil.depthFail)
                                                      : uint8_t(StencilOp::StencilOp_Keep);
        k.stencilPass = (k.stencilEnabled != 0u) ? uint8_t(state.stencil.bothFail)
                                                 : uint8_t(StencilOp::StencilOp_Keep);
        k.stencilMask = (k.stencilEnabled != 0u) ? uint8_t(state.stencil.mask & 0xFFu) : 0xFFu;
        k.colorMask = uint8_t(state.colorMask);
        return k;
    }

    void FillFragmentUniforms(
        GPUFragmentUniforms &fu, bool hasMaterialArrays, bool usesPalette)
    {
        if (usesPalette)
        {
            memcpy(fu.colors, palette4, sizeof(fu.colors));
        }
        fu.viewport[0] = state.viewportUniform[0];
        fu.viewport[1] = state.viewportUniform[1];
        fu.alphaRef = state.alphaTest.alphaRef;
        fu.alphaTestEnabled = state.alphaTest.enabled ? 1 : 0;
        fu.circleTransAndMode[0] = state.circleTrans[0];
        fu.circleTransAndMode[1] = state.circleTrans[1];
        fu.circleTransAndMode[2] = state.circleTrans[2];
        fu.circleTransAndMode[3] = float(state.currentDrawMode);

        if (sunRimDirty)
        {
            const bool inSceneFbo = (activeFb != RENDER_FRAMEBUFFER_INVALID && activeFb != 0u);
            HD2DShadows_GetActiveDefaultUniforms(
                state.depth.enabled, inSceneFbo, cachedSun, cachedRim);
            sunRimDirty = false;
        }
        fu.sunDir[0] = cachedSun[0];
        fu.sunDir[1] = cachedSun[1];
        fu.sunDir[2] = cachedSun[2];
        fu.sunDir[3] = hasMaterialArrays ? 1.0f : 0.0f;
        fu.rimLight[0] = cachedRim[0];
        fu.rimLight[1] = cachedRim[1];
        fu.rimLight[2] = cachedRim[2];
        fu.rimLight[3] = cachedRim[3];
    }

    bool CheckHasMaterialArrays(texture_handle_t texArray)
    {
        if (s_exec.worldSamplerCount < 4u)
        {
            return false;
        }
        if (cachedMatValid && cachedMatTexArray == texArray)
        {
            return cachedMatHasArrays;
        }
        texture_handle_t normArr = RENDER_TEXTUREHANDLE_INVALID;
        texture_handle_t emisArr = RENDER_TEXTUREHANDLE_INVALID;
        RenderGPUDevice_GetPairedMaterialArrays(texArray, normArr, emisArr);
        cachedMatTexArray = texArray;
        cachedMatHasArrays = (normArr != RENDER_TEXTUREHANDLE_INVALID &&
                              emisArr != RENDER_TEXTUREHANDLE_INVALID);
        cachedMatValid = true;
        return cachedMatHasArrays;
    }

    void AppendDraw(
        SDL_GPUPrimitiveType primType,
        texture_handle_t tex2D,
        texture_handle_t texArray,
        bool useArray,
        const glm::mat4 &model,
        const GenericVertex *verts,
        uint32_t vertCount,
        bool isQuad,
        bool isIdentityModel = true,
        uint8_t wrapMode = 0u)
    {
        if (vertCount == 0u)
        {
            return;
        }
        if (scissorEnabled && (scissor.w <= 0 || scissor.h <= 0))
        {
            return; // Fully clipped
        }

        EnsurePass(false, false, false);
        GPUPassRecord &passRec = s_exec.passes[size_t(currentPassIdx)];

        const PipelineKey pKey = BuildPipelineKey(primType);
        const uint8_t stRef = uint8_t(state.stencil.ref & 0xFFu);
        const bool hasMaterialArrays = useArray ? CheckHasMaterialArrays(texArray) : false;
        const bool usesPalette = DrawModeUsesPalette(state.currentDrawMode);
        const uint32_t effPaletteVer = usesPalette ? paletteVersion : 0u;

        const uint32_t firstVertex = uint32_t(s_exec.vertices.size());
        const size_t oldVertCount = s_exec.vertices.size();
        s_exec.vertices.resize(oldVertCount + size_t(vertCount));
        memcpy(
            s_exec.vertices.data() + oldVertCount,
            verts,
            size_t(vertCount) * sizeof(GenericVertex));

        // Fast-path merge with previous batch in the same pass via generation tags!
        // Avoids 608 B palette/fragment memcpy + 128 B matrix memcpy + 736 B memcmp per sprite.
        if (passRec.batchCount > 0u)
        {
            GPUDrawBatch &prev = s_exec.batches.back();
            const bool sameTex =
                (prev.useArray == useArray) &&
                (useArray ? (prev.texArray == texArray)
                          : (prev.tex2D == tex2D && prev.wrapMode == wrapMode));
            if (sameTex && prev.pipelineKey == pKey && prev.stencilRef == stRef &&
                prev.scissorEnabled == scissorEnabled &&
                prev.vpVersion == vpVersion &&
                (!scissorEnabled || prev.scissorVersion == scissorVersion) &&
                prev.projVersion == projVersion &&
                prev.fragBaseVersion == fragBaseVersion &&
                prev.paletteVersion == effPaletteVer &&
                prev.hasMaterialArrays == hasMaterialArrays &&
                ((isIdentityModel && prev.isIdentityModel) ||
                 (!isIdentityModel && !prev.isIdentityModel &&
                  memcmp(prev.vUniforms.model, glm::value_ptr(model), sizeof(prev.vUniforms.model)) ==
                      0)))
            {
                prev.vertexCount += vertCount;
                if (isQuad)
                {
                    prev.mergedQuads++;
                }
                return;
            }
        }

        static const float kIdentityMat4[16] = {
            1.f, 0.f, 0.f, 0.f,
            0.f, 1.f, 0.f, 0.f,
            0.f, 0.f, 1.f, 0.f,
            0.f, 0.f, 0.f, 1.f,
        };

        s_exec.batches.emplace_back();
        GPUDrawBatch &batch = s_exec.batches.back();
        batch.pipelineKey = pKey;
        batch.tex2D = tex2D;
        batch.texArray = texArray;
        batch.useArray = useArray;
        batch.wrapMode = useArray ? 0u : wrapMode;
        batch.stencilRef = stRef;
        batch.viewport = viewport;
        batch.scissorEnabled = scissorEnabled;
        batch.scissor = scissor;
        batch.vpVersion = vpVersion;
        batch.scissorVersion = scissorVersion;
        batch.projVersion = projVersion;
        batch.fragBaseVersion = fragBaseVersion;
        batch.paletteVersion = effPaletteVer;
        batch.isIdentityModel = isIdentityModel;
        batch.hasMaterialArrays = hasMaterialArrays;

        memcpy(batch.vUniforms.projectionView, glm::value_ptr(projection), sizeof(batch.vUniforms.projectionView));
        if (isIdentityModel)
        {
            memcpy(batch.vUniforms.model, kIdentityMat4, sizeof(batch.vUniforms.model));
            if (lastVIsIdentity && lastVProjVersion == projVersion && lastVUniformId != 0u)
            {
                batch.vUniformId = lastVUniformId;
            }
            else
            {
                batch.vUniformId = nextUniformId++;
                lastVUniformId = batch.vUniformId;
                lastVProjVersion = projVersion;
                lastVIsIdentity = true;
            }
        }
        else
        {
            memcpy(batch.vUniforms.model, glm::value_ptr(model), sizeof(batch.vUniforms.model));
            batch.vUniformId = nextUniformId++;
            lastVIsIdentity = false;
        }

        FillFragmentUniforms(batch.fUniforms, hasMaterialArrays, usesPalette);
        if (lastFUniformId != 0u && lastFFragBaseVersion == fragBaseVersion &&
            lastFPaletteVersion == effPaletteVer &&
            lastFHasMaterialArrays == hasMaterialArrays)
        {
            batch.fUniformId = lastFUniformId;
        }
        else
        {
            batch.fUniformId = nextUniformId++;
            lastFUniformId = batch.fUniformId;
            lastFFragBaseVersion = fragBaseVersion;
            lastFPaletteVersion = effPaletteVer;
            lastFHasMaterialArrays = hasMaterialArrays;
        }

        batch.firstVertex = firstVertex;
        batch.vertexCount = vertCount;
        batch.mergedQuads = isQuad ? 1u : 0u;
        passRec.batchCount++;
    }

    void AppendStripAsTriangles(
        texture_handle_t tex2D,
        texture_handle_t texArray,
        bool useArray,
        const glm::mat4 &model,
        const GenericVertex *stripVerts,
        int stripCount,
        bool isQuad,
        bool isIdentityModel = true,
        uint8_t wrapMode = 0u)
    {
        if (stripCount < 3)
        {
            return;
        }
        GenericVertex triBuf[24]; // Max 10-vertex sitting strip -> 8 tris -> 24 verts
        int triCount = 0;
        for (int i = 0; i + 2 < stripCount && triCount + 3 <= 24; ++i)
        {
            if ((i & 1) == 0)
            {
                triBuf[triCount++] = stripVerts[i];
                triBuf[triCount++] = stripVerts[i + 1];
                triBuf[triCount++] = stripVerts[i + 2];
            }
            else
            {
                triBuf[triCount++] = stripVerts[i + 1];
                triBuf[triCount++] = stripVerts[i];
                triBuf[triCount++] = stripVerts[i + 2];
            }
        }
        AppendDraw(
            SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
            tex2D,
            texArray,
            useArray,
            model,
            triBuf,
            uint32_t(triCount),
            isQuad,
            isIdentityModel,
            wrapMode);
    }
};

static void EmitQuad(ReplayCursor &cur, const DrawQuadCmd &cmd)
{
    const float uv[8] = {
        0.0f,  cmd.v0 + cmd.v,
        cmd.u, cmd.v0 + cmd.v,
        0.0f,  cmd.v0,
        cmd.u, cmd.v0,
    };
    const float vNorm[8] = {
        0.0f,             float(cmd.height),
        float(cmd.width), float(cmd.height),
        0.0f,             0.0f,
        float(cmd.width), 0.0f,
    };
    const float vMir[8] = {
        float(cmd.width), float(cmd.height),
        0.0f,             float(cmd.height),
        float(cmd.width), 0.0f,
        0.0f,             0.0f,
    };
    const float *vb = cmd.mirrored ? vMir : vNorm;
    const float4 &colRef = RenderState_ResolveColor(cmd.color, &cur.state);
    const uint32_t col = PackColorRGBA8(colRef);

    // Bake translation into vertices so consecutive quads merge into one batch!
    const float tx = cur.state.modelTranslation[0] + float(cmd.x);
    const float ty = cur.state.modelTranslation[1] + float(cmd.y);
    const float tz = cur.state.modelTranslation[2] + cmd.depth;

    const GenericVertex strip[4] = {
        { { tx + vb[0], ty + vb[1] }, tz, { uv[0], uv[1] }, col, { 0.f, 0.f, 1.f }, cmd.layer },
        { { tx + vb[2], ty + vb[3] }, tz, { uv[2], uv[3] }, col, { 0.f, 0.f, 1.f }, cmd.layer },
        { { tx + vb[4], ty + vb[5] }, tz, { uv[4], uv[5] }, col, { 0.f, 0.f, 1.f }, cmd.layer },
        { { tx + vb[6], ty + vb[7] }, tz, { uv[6], uv[7] }, col, { 0.f, 0.f, 1.f }, cmd.layer },
    };

    const bool useArray = (cmd.layer >= 0.0f);
    texture_handle_t tex2D = RenderGPUDevice_GetWhiteTextureHandle();
    texture_handle_t texArr = RENDER_TEXTUREHANDLE_INVALID;
    uint8_t wrapMode = 0u;
    if (useArray)
    {
        texArr = (cmd.texture != RENDER_TEXTUREHANDLE_INVALID &&
                  RenderGPUDevice_IsArtArrayTexture(cmd.texture))
                     ? cmd.texture
                     : RenderGPUDevice_ArtArrayTexture();
    }
    else
    {
        tex2D = cmd.texture;
        // Tiled GUI quads (CGUIGumppicTiled, CGUIResizepic, sliders) rely on
        // UV wrapping outside [0, 1]; keep non-tiling axes clamped to prevent edge bleed.
        constexpr float kRepeatEps = 1e-5f;
        if (cmd.u > 1.0f + kRepeatEps || cmd.u < -kRepeatEps)
        {
            wrapMode |= 1u;
        }
        if (cmd.v0 + cmd.v > 1.0f + kRepeatEps || cmd.v0 < -kRepeatEps ||
            cmd.v0 + cmd.v < -kRepeatEps)
        {
            wrapMode |= 2u;
        }
    }

    cur.AppendStripAsTriangles(
        tex2D, texArr, useArray, glm::mat4(1.0f), strip, 4, true, true, wrapMode);
}

static void EmitUntexturedQuad(ReplayCursor &cur, const DrawUntexturedQuadCmd &cmd)
{
    const float4 &colRef = RenderState_ResolveColor(cmd.color, &cur.state);
    const uint32_t col = PackColorRGBA8(colRef);
    const float tx = cur.state.modelTranslation[0] + float(cmd.x);
    const float ty = cur.state.modelTranslation[1] + float(cmd.y);
    const float tz = cur.state.modelTranslation[2];
    const float w = float(cmd.width);
    const float h = float(cmd.height);

    const GenericVertex strip[4] = {
        { { tx, ty + h }, tz, { 0.f, 0.f }, col, { 0.f, 0.f, 1.f }, -1.f },
        { { tx + w, ty + h }, tz, { 0.f, 0.f }, col, { 0.f, 0.f, 1.f }, -1.f },
        { { tx, ty }, tz, { 0.f, 0.f }, col, { 0.f, 0.f, 1.f }, -1.f },
        { { tx + w, ty }, tz, { 0.f, 0.f }, col, { 0.f, 0.f, 1.f }, -1.f },
    };

    cur.AppendStripAsTriangles(
        RenderGPUDevice_GetWhiteTextureHandle(),
        RENDER_TEXTUREHANDLE_INVALID,
        false,
        glm::mat4(1.0f),
        strip,
        4,
        true);
}

static void EmitLandTile(ReplayCursor &cur, const DrawLandTileCmd &cmd)
{
    const uint32_t col = PackColorRGBA8(cur.state.color);
    const float tx = cur.state.modelTranslation[0] + float(cmd.x) - 22.0f;
    const float ty = cur.state.modelTranslation[1] + float(cmd.y) - 22.0f;
    const float tz = cur.state.modelTranslation[2] + cmd.depth;
    const float layer = float(cmd.layer);

    const GenericVertex strip[4] = {
        { { tx + 22.0f, ty + float(-cmd.rect.x) },
          tz,
          { 0.0f, 0.0f },
          col,
          { cmd.normals[0][0], cmd.normals[0][1], cmd.normals[0][2] },
          layer },
        { { tx + 0.0f, ty + float(22 - cmd.rect.y) },
          tz,
          { 0.0f, cmd.v },
          col,
          { cmd.normals[3][0], cmd.normals[3][1], cmd.normals[3][2] },
          layer },
        { { tx + 44.0f, ty + float(22 - cmd.rect.h) },
          tz,
          { cmd.u, 0.0f },
          col,
          { cmd.normals[1][0], cmd.normals[1][1], cmd.normals[1][2] },
          layer },
        { { tx + 22.0f, ty + float(44 - cmd.rect.w) },
          tz,
          { cmd.u, cmd.v },
          col,
          { cmd.normals[2][0], cmd.normals[2][1], cmd.normals[2][2] },
          layer },
    };

    const bool useArray = (cmd.layer >= 0);
    texture_handle_t tex2D = RenderGPUDevice_GetWhiteTextureHandle();
    texture_handle_t texArr = RENDER_TEXTUREHANDLE_INVALID;
    if (useArray)
    {
        texArr = (cmd.texture != RENDER_TEXTUREHANDLE_INVALID &&
                  RenderGPUDevice_IsArtArrayTexture(cmd.texture))
                     ? cmd.texture
                     : RenderGPUDevice_ArtArrayTexture();
    }
    else
    {
        tex2D = cmd.texture;
    }

    cur.AppendStripAsTriangles(tex2D, texArr, useArray, glm::mat4(1.0f), strip, 4, true);
}

static void EmitRotatedQuad(ReplayCursor &cur, const DrawRotatedQuadCmd &cmd)
{
    const float uv[8] = { 0.0f, cmd.v, cmd.u, cmd.v, 0.0f, 0.0f, cmd.u, 0.0f };
    const float vNorm[8] = {
        0.0f,             float(cmd.height),
        float(cmd.width), float(cmd.height),
        0.0f,             0.0f,
        float(cmd.width), 0.0f,
    };
    const float vMir[8] = {
        float(cmd.width), float(cmd.height),
        0.0f,             float(cmd.height),
        float(cmd.width), 0.0f,
        0.0f,             0.0f,
    };
    const float *vb = cmd.mirrored ? vMir : vNorm;
    const float4 &colRef = RenderState_ResolveColor(cmd.color, &cur.state);
    const uint32_t col = PackColorRGBA8(colRef);

    const GenericVertex strip[4] = {
        { { vb[0], vb[1] }, cmd.depth, { uv[0], uv[1] }, col, { 0.f, 0.f, 1.f }, -1.f },
        { { vb[2], vb[3] }, cmd.depth, { uv[2], uv[3] }, col, { 0.f, 0.f, 1.f }, -1.f },
        { { vb[4], vb[5] }, cmd.depth, { uv[4], uv[5] }, col, { 0.f, 0.f, 1.f }, -1.f },
        { { vb[6], vb[7] }, cmd.depth, { uv[6], uv[7] }, col, { 0.f, 0.f, 1.f }, -1.f },
    };

    glm::mat4 model(1.0f);
    model = glm::translate(
        model,
        glm::vec3(
            cur.state.modelTranslation[0],
            cur.state.modelTranslation[1],
            cur.state.modelTranslation[2]));
    model = glm::translate(model, glm::vec3(float(cmd.x), float(cmd.y), 0.0f));
    model = glm::rotate(model, glm::radians(cmd.angle), glm::vec3(0.0f, 0.0f, 1.0f));

    cur.AppendStripAsTriangles(
        cmd.texture, RENDER_TEXTUREHANDLE_INVALID, false, model, strip, 4, false, false);
}

static void EmitCharacterSitting(ReplayCursor &cur, const DrawCharacterSittingCmd &cmd)
{
    static const float kSittingOffset = 8.0f;
    const float width = float(cmd.width);
    const float height = float(cmd.height);
    const float h03 = height * cmd.h3mod;
    const float h06 = height * cmd.h6mod;
    const float h09 = height * cmd.h9mod;
    const float widthOffset = width + kSittingOffset;
    const uint32_t col = PackColorRGBA8(cur.state.color);

    GenericVertex verts[10];
    int n = 0;

    if (cmd.mirror)
    {
        if (cmd.h3mod != 0.0f)
        {
            verts[n++] = { { width, 0.0f }, cmd.depth, { 0.0f, 0.0f }, col, { 0.f, 0.f, 1.f }, -1.f };
            verts[n++] = { { 0.0f, 0.0f }, cmd.depth, { 1.0f, 0.0f }, col, { 0.f, 0.f, 1.f }, -1.f };
            verts[n++] = { { width, h03 }, cmd.depth, { 0.0f, cmd.h3mod }, col, { 0.f, 0.f, 1.f }, -1.f };
            verts[n++] = { { 0.0f, h03 }, cmd.depth, { 1.0f, cmd.h3mod }, col, { 0.f, 0.f, 1.f }, -1.f };
        }
        if (cmd.h6mod != 0.0f)
        {
            if (cmd.h3mod == 0.0f)
            {
                verts[n++] = { { width, 0.0f }, cmd.depth, { 0.0f, 0.0f }, col, { 0.f, 0.f, 1.f }, -1.f };
                verts[n++] = { { 0.0f, 0.0f }, cmd.depth, { 1.0f, 0.0f }, col, { 0.f, 0.f, 1.f }, -1.f };
            }
            verts[n++] = { { widthOffset, h06 }, cmd.depth, { 0.0f, cmd.h6mod }, col, { 0.f, 0.f, 1.f }, -1.f };
            verts[n++] = { { kSittingOffset, h06 }, cmd.depth, { 1.0f, cmd.h6mod }, col, { 0.f, 0.f, 1.f }, -1.f };
        }
        if (cmd.h9mod != 0.0f)
        {
            if (cmd.h6mod == 0.0f)
            {
                verts[n++] = { { widthOffset, 0.0f }, cmd.depth, { 0.0f, 0.0f }, col, { 0.f, 0.f, 1.f }, -1.f };
                verts[n++] = { { kSittingOffset, 0.0f }, cmd.depth, { 1.0f, 0.0f }, col, { 0.f, 0.f, 1.f }, -1.f };
            }
            verts[n++] = { { widthOffset, h09 }, cmd.depth, { 0.0f, 1.0f }, col, { 0.f, 0.f, 1.f }, -1.f };
            verts[n++] = { { kSittingOffset, h09 }, cmd.depth, { 1.0f, 1.0f }, col, { 0.f, 0.f, 1.f }, -1.f };
        }
    }
    else
    {
        if (cmd.h3mod != 0.0f)
        {
            verts[n++] = { { kSittingOffset, 0.0f }, cmd.depth, { 0.0f, 0.0f }, col, { 0.f, 0.f, 1.f }, -1.f };
            verts[n++] = { { widthOffset, 0.0f }, cmd.depth, { 1.0f, 0.0f }, col, { 0.f, 0.f, 1.f }, -1.f };
            verts[n++] = { { kSittingOffset, h03 }, cmd.depth, { 0.0f, cmd.h3mod }, col, { 0.f, 0.f, 1.f }, -1.f };
            verts[n++] = { { widthOffset, h03 }, cmd.depth, { 1.0f, cmd.h3mod }, col, { 0.f, 0.f, 1.f }, -1.f };
        }
        if (cmd.h6mod != 0.0f)
        {
            if (cmd.h3mod == 0.0f)
            {
                verts[n++] = { { kSittingOffset, 0.0f }, cmd.depth, { 0.0f, 0.0f }, col, { 0.f, 0.f, 1.f }, -1.f };
                verts[n++] = { { widthOffset, 0.0f }, cmd.depth, { 1.0f, 0.0f }, col, { 0.f, 0.f, 1.f }, -1.f };
            }
            verts[n++] = { { 0.0f, h06 }, cmd.depth, { 0.0f, cmd.h6mod }, col, { 0.f, 0.f, 1.f }, -1.f };
            verts[n++] = { { width, h06 }, cmd.depth, { 1.0f, cmd.h6mod }, col, { 0.f, 0.f, 1.f }, -1.f };
        }
        if (cmd.h9mod != 0.0f)
        {
            if (cmd.h6mod == 0.0f)
            {
                verts[n++] = { { 0.0f, 0.0f }, cmd.depth, { 0.0f, 0.0f }, col, { 0.f, 0.f, 1.f }, -1.f };
                verts[n++] = { { width, 0.0f }, cmd.depth, { 1.0f, 0.0f }, col, { 0.f, 0.f, 1.f }, -1.f };
            }
            verts[n++] = { { 0.0f, h09 }, cmd.depth, { 0.0f, 1.0f }, col, { 0.f, 0.f, 1.f }, -1.f };
            verts[n++] = { { width, h09 }, cmd.depth, { 1.0f, 1.0f }, col, { 0.f, 0.f, 1.f }, -1.f };
        }
    }

    if (n > 0)
    {
        const float tx = cur.state.modelTranslation[0] + float(cmd.x);
        const float ty = cur.state.modelTranslation[1] + float(cmd.y);
        const float tz = cur.state.modelTranslation[2];
        for (int i = 0; i < n; ++i)
        {
            verts[i].pos[0] += tx;
            verts[i].pos[1] += ty;
            verts[i].z += tz;
        }
        cur.AppendStripAsTriangles(
            cmd.texture, RENDER_TEXTUREHANDLE_INVALID, false, glm::mat4(1.0f), verts, n, false);
    }
}

static void EmitShadow(ReplayCursor &cur, const DrawShadowCmd &cmd)
{
    if (HD2DPassHost_IsActive())
    {
        if (cmd.keepBlend)
        {
            cur.state.blend.enabled = true;
            cur.state.blend.src = BlendFactor::BlendFactor_SrcAlpha;
            cur.state.blend.dst = BlendFactor::BlendFactor_OneMinusSrcAlpha;
            cur.state.blend.equation = BlendEquation::BlendEquation_Add;
        }
        else
        {
            cur.state.blend.enabled = false;
        }
        return;
    }

    const float width = float(cmd.width);
    const float height = float(cmd.height) * 0.5f;
    const float tx = cur.state.modelTranslation[0] + float(cmd.x);
    const float ty = cur.state.modelTranslation[1] + float(cmd.y) + height * 0.75f;
    const float tz = cur.state.modelTranslation[2] + cmd.depth;
    const float ratio = (width > 0.0f) ? (height / width) : 0.0f;
    const uint32_t col = PackColorRGBA8(cur.state.color);

    GenericVertex strip[4];
    if (cmd.mirror)
    {
        strip[0] = { { tx + width, ty + height }, tz, { 0.f, 1.f }, col, { 0.f, 0.f, 1.f }, -1.f };
        strip[1] = { { tx, ty + height }, tz, { 1.f, 1.f }, col, { 0.f, 0.f, 1.f }, -1.f };
        strip[2] = { { tx + width * (ratio + 1.f), ty }, tz, { 0.f, 0.f }, col, { 0.f, 0.f, 1.f }, -1.f };
        strip[3] = { { tx + width * ratio, ty }, tz, { 1.f, 0.f }, col, { 0.f, 0.f, 1.f }, -1.f };
    }
    else
    {
        strip[0] = { { tx, ty + height }, tz, { 0.f, 1.f }, col, { 0.f, 0.f, 1.f }, -1.f };
        strip[1] = { { tx + width, ty + height }, tz, { 1.f, 1.f }, col, { 0.f, 0.f, 1.f }, -1.f };
        strip[2] = { { tx + width * ratio, ty }, tz, { 0.f, 0.f }, col, { 0.f, 0.f, 1.f }, -1.f };
        strip[3] = { { tx + width * (ratio + 1.f), ty }, tz, { 1.f, 0.f }, col, { 0.f, 0.f, 1.f }, -1.f };
    }

    cur.state.blend.enabled = true;
    cur.state.blend.src = BlendFactor::BlendFactor_DstColor;
    cur.state.blend.dst = BlendFactor::BlendFactor_Zero;
    cur.state.blend.equation = BlendEquation::BlendEquation_Add;

    cur.AppendStripAsTriangles(
        cmd.texture, RENDER_TEXTUREHANDLE_INVALID, false, glm::mat4(1.0f), strip, 4, true);

    if (cmd.keepBlend)
    {
        cur.state.blend.enabled = true;
        cur.state.blend.src = BlendFactor::BlendFactor_SrcAlpha;
        cur.state.blend.dst = BlendFactor::BlendFactor_OneMinusSrcAlpha;
        cur.state.blend.equation = BlendEquation::BlendEquation_Add;
    }
    else
    {
        cur.state.blend.enabled = false;
    }
}

static void EmitCircle(ReplayCursor &cur, const DrawCircleCmd &cmd)
{
    const float twoPi = float(kPi * 2.0);
    const float radius = cmd.radius;
    const uint32_t centerColor = PackColorRGBA8(cur.state.color);
    const uint32_t edgeColor = (cmd.gradientMode != 0) ? 0x00000000u : centerColor;
    const float cx = cur.state.modelTranslation[0] + float(cmd.x);
    const float cy = cur.state.modelTranslation[1] + float(cmd.y);
    const float cz = cur.state.modelTranslation[2];

    static constexpr int kSlices = 180;
    GenericVertex tris[kSlices * 3];
    int idx = 0;
    for (int i = 0; i < kSlices; ++i)
    {
        const float a0 = (float(i) / float(kSlices)) * twoPi;
        const float a1 = (float(i + 1) / float(kSlices)) * twoPi;
        tris[idx++] = { { cx, cy }, cz, { 0.5f, 0.5f }, centerColor, { 0.f, 0.f, 1.f }, -1.f };
        tris[idx++] = { { cx + cosf(a0) * radius, cy + sinf(a0) * radius },
                        cz,
                        { 0.5f, 0.5f },
                        edgeColor,
                        { 0.f, 0.f, 1.f },
                        -1.f };
        tris[idx++] = { { cx + cosf(a1) * radius, cy + sinf(a1) * radius },
                        cz,
                        { 0.5f, 0.5f },
                        edgeColor,
                        { 0.f, 0.f, 1.f },
                        -1.f };
    }

    cur.AppendDraw(
        SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        RenderGPUDevice_GetWhiteTextureHandle(),
        RENDER_TEXTUREHANDLE_INVALID,
        false,
        glm::mat4(1.0f),
        tris,
        uint32_t(idx),
        false);
}

static void EmitLine(ReplayCursor &cur, const DrawLineCmd &cmd)
{
    cur.state.blend.enabled = true;
    cur.state.blend.src = BlendFactor::BlendFactor_SrcAlpha;
    cur.state.blend.dst = BlendFactor::BlendFactor_OneMinusSrcAlpha;
    cur.state.blend.equation = BlendEquation::BlendEquation_Add;

    const float4 &colRef = RenderState_ResolveColor(cmd.color, &cur.state);
    const uint32_t col = PackColorRGBA8(colRef);
    const float tx = cur.state.modelTranslation[0];
    const float ty = cur.state.modelTranslation[1];
    const float tz = cur.state.modelTranslation[2];

    const GenericVertex verts[2] = {
        { { tx + float(cmd.x0), ty + float(cmd.y0) }, tz, { 0.f, 0.f }, col, { 0.f, 0.f, 1.f }, -1.f },
        { { tx + float(cmd.x1), ty + float(cmd.y1) }, tz, { 1.f, 1.f }, col, { 0.f, 0.f, 1.f }, -1.f },
    };

    cur.AppendDraw(
        SDL_GPU_PRIMITIVETYPE_LINELIST,
        RenderGPUDevice_GetWhiteTextureHandle(),
        RENDER_TEXTUREHANDLE_INVALID,
        false,
        glm::mat4(1.0f),
        verts,
        2u,
        false);

    cur.state.blend.enabled = false;
}

static void ParseCommandList(
    RenderCmdList *cmdList, uint32_t swapchainW, uint32_t swapchainH)
{
    if (s_exec.vertices.capacity() < 65536u)
    {
        s_exec.vertices.reserve(65536u);
    }
    if (s_exec.batches.capacity() < 1024u)
    {
        s_exec.batches.reserve(1024u);
    }
    s_exec.vertices.clear();
    s_exec.batches.clear();
    s_exec.passes.clear();
    HD2DShadows_SetPass1cRimActive(false);

    ReplayCursor cur;
    cur.state = Render_DefaultState();
    cur.swapchainW = swapchainW;
    cur.swapchainH = swapchainH;
    cur.defaultPixelScale = Render_GetDefaultPixelScale();
    cur.RefreshTargetInfo();

    // Default full-window ortho viewport until SetViewParamsCmd arrives
    const int logicalW = std::max(1, int(float(swapchainW) / cur.defaultPixelScale + 0.5f));
    const int logicalH = std::max(1, int(float(swapchainH) / cur.defaultPixelScale + 0.5f));
    SetViewParamsCmd defaultVp = {};
    defaultVp.scene_x = 0;
    defaultVp.scene_y = 0;
    defaultVp.scene_width = logicalW;
    defaultVp.scene_height = logicalH;
    defaultVp.window_width = logicalW;
    defaultVp.window_height = logicalH;
    defaultVp.camera_nearZ = -150;
    defaultVp.camera_farZ = 150;
    defaultVp.scene_scale = 1.0f;
    cur.UpdateViewParams(defaultVp);

    const char *cmd = cmdList->data;
    const uint32_t usedBytes = cmdList->size - cmdList->remainingSize;
    const char *listEnd = cmd + usedBytes;

    while (cmd < listEnd)
    {
        const RenderCommandType type = *reinterpret_cast<const RenderCommandType *>(cmd);
        cmd += sizeof(type);

        switch (type)
        {
            case RenderCommandType::Cmd_DrawQuad:
            {
                const auto &c = *reinterpret_cast<const DrawQuadCmd *>(cmd);
                cmd += sizeof(c);
                EmitQuad(cur, c);
                break;
            }
            case RenderCommandType::Cmd_DrawRotatedQuad:
            {
                const auto &c = *reinterpret_cast<const DrawRotatedQuadCmd *>(cmd);
                cmd += sizeof(c);
                EmitRotatedQuad(cur, c);
                break;
            }
            case RenderCommandType::Cmd_DrawCharacterSitting:
            {
                const auto &c = *reinterpret_cast<const DrawCharacterSittingCmd *>(cmd);
                cmd += sizeof(c);
                EmitCharacterSitting(cur, c);
                break;
            }
            case RenderCommandType::Cmd_DrawLandTile:
            {
                const auto &c = *reinterpret_cast<const DrawLandTileCmd *>(cmd);
                cmd += sizeof(c);
                EmitLandTile(cur, c);
                break;
            }
            case RenderCommandType::Cmd_DrawShadow:
            {
                const auto &c = *reinterpret_cast<const DrawShadowCmd *>(cmd);
                cmd += sizeof(c);
                EmitShadow(cur, c);
                break;
            }
            case RenderCommandType::Cmd_DrawCircle:
            {
                const auto &c = *reinterpret_cast<const DrawCircleCmd *>(cmd);
                cmd += sizeof(c);
                EmitCircle(cur, c);
                break;
            }
            case RenderCommandType::Cmd_DrawUntexturedQuad:
            {
                const auto &c = *reinterpret_cast<const DrawUntexturedQuadCmd *>(cmd);
                cmd += sizeof(c);
                EmitUntexturedQuad(cur, c);
                break;
            }
            case RenderCommandType::Cmd_DrawLine:
            {
                const auto &c = *reinterpret_cast<const DrawLineCmd *>(cmd);
                cmd += sizeof(c);
                EmitLine(cur, c);
                break;
            }
            case RenderCommandType::Cmd_ClearRT:
            {
                const auto &c = *reinterpret_cast<const ClearRTCmd *>(cmd);
                cmd += sizeof(c);
                const bool clrC = (c.clearMask & ClearRT::ClearRT_Color) != 0;
                const bool clrD = (c.clearMask & ClearRT::ClearRT_Depth) != 0;
                const bool clrS = (c.clearMask & ClearRT::ClearRT_Stencil) != 0;
                cur.EnsurePass(clrC, clrD, clrS);
                break;
            }
            case RenderCommandType::Cmd_FlushState:
            {
                cmd += sizeof(FlushStateCmd);
                cur.state.modelTranslation = { 0.f, 0.f, 0.f };
                if (cur.state.currentDrawMode != 0)
                {
                    cur.state.currentDrawMode = 0;
                    cur.fragBaseVersion++;
                }
                break;
            }
            case RenderCommandType::Cmd_SetTexture:
            {
                const auto &c = *reinterpret_cast<const SetTextureCmd *>(cmd);
                cmd += sizeof(c);
                cur.state.texture.texture = c.texture;
                cur.state.texture.type = c.type;
                break;
            }
            case RenderCommandType::Cmd_SetFrameBuffer:
            {
                const auto &c = *reinterpret_cast<const SetFrameBufferCmd *>(cmd);
                cmd += sizeof(c);
                cur.state.framebuffer = c.frameBuffer;
                const framebuffer_handle_t nextFb =
                    (c.frameBuffer.handle != RENDER_FRAMEBUFFER_INVALID &&
                     c.frameBuffer.handle != 0u)
                        ? c.frameBuffer.handle
                        : RENDER_FRAMEBUFFER_INVALID;
                if (nextFb != cur.activeFb)
                {
                    cur.activeFb = nextFb;
                    cur.fragBaseVersion++;
                    cur.sunRimDirty = true;
                }
                cur.RefreshTargetInfo();
                if (cur.scissorEnabled)
                {
                    cur.UpdateScissor(
                        true,
                        cur.state.scissor.x,
                        cur.state.scissor.y,
                        cur.state.scissor.width,
                        cur.state.scissor.height);
                }
                break;
            }
            case RenderCommandType::Cmd_AlphaTest:
            {
                const auto &c = *reinterpret_cast<const AlphaTestCmd *>(cmd);
                cmd += sizeof(c);
                if (!cur.state.alphaTest.enabled || cur.state.alphaTest.alphaRef != c.ref)
                {
                    cur.fragBaseVersion++;
                }
                cur.state.alphaTest.enabled = true;
                cur.state.alphaTest.func = c.func;
                cur.state.alphaTest.alphaRef = c.ref;
                break;
            }
            case RenderCommandType::Cmd_DisableAlphaTest:
            {
                cmd += sizeof(DisableAlphaTestCmd);
                if (cur.state.alphaTest.enabled)
                {
                    cur.state.alphaTest.enabled = false;
                    cur.fragBaseVersion++;
                }
                break;
            }
            case RenderCommandType::Cmd_SetDrawMode:
            {
                const auto &c = *reinterpret_cast<const SetDrawModeCmd *>(cmd);
                cmd += sizeof(c);
                if (cur.state.currentDrawMode != c.drawMode)
                {
                    cur.state.currentDrawMode = c.drawMode;
                    cur.fragBaseVersion++;
                }
                break;
            }
            case RenderCommandType::Cmd_BlendState:
            {
                const auto &c = *reinterpret_cast<const BlendStateCmd *>(cmd);
                cmd += sizeof(c);
                cur.state.blend.enabled = true;
                cur.state.blend.src = c.src;
                cur.state.blend.dst = c.dst;
                cur.state.blend.equation = c.equation;
                break;
            }
            case RenderCommandType::Cmd_DisableBlendState:
            {
                cmd += sizeof(DisableBlendStateCmd);
                cur.state.blend.enabled = false;
                break;
            }
            case RenderCommandType::Cmd_StencilState:
            {
                const auto &c = *reinterpret_cast<const StencilStateCmd *>(cmd);
                cmd += sizeof(c);
                cur.state.stencil.enabled = true;
                cur.state.stencil.func = c.func;
                cur.state.stencil.stencilFail = c.stencilFail;
                cur.state.stencil.depthFail = c.depthFail;
                cur.state.stencil.bothFail = c.bothFail;
                cur.state.stencil.ref = c.ref;
                cur.state.stencil.mask = c.mask;
                break;
            }
            case RenderCommandType::Cmd_DisableStencilState:
            {
                cmd += sizeof(DisableStencilStateCmd);
                cur.state.stencil.enabled = false;
                break;
            }
            case RenderCommandType::Cmd_EnableStencilState:
            {
                cmd += sizeof(EnableStencilStateCmd);
                cur.state.stencil.enabled = true;
                break;
            }
            case RenderCommandType::Cmd_DepthState:
            {
                const auto &c = *reinterpret_cast<const DepthStateCmd *>(cmd);
                cmd += sizeof(c);
                if (!cur.state.depth.enabled)
                {
                    cur.state.depth.enabled = true;
                    cur.fragBaseVersion++;
                    cur.sunRimDirty = true;
                }
                cur.state.depth.func = c.func;
                break;
            }
            case RenderCommandType::Cmd_DisableDepthState:
            {
                cmd += sizeof(DisableDepthStateCmd);
                if (cur.state.depth.enabled)
                {
                    cur.state.depth.enabled = false;
                    cur.fragBaseVersion++;
                    cur.sunRimDirty = true;
                }
                break;
            }
            case RenderCommandType::Cmd_EnableDepthState:
            {
                cmd += sizeof(EnableDepthStateCmd);
                if (!cur.state.depth.enabled)
                {
                    cur.state.depth.enabled = true;
                    cur.fragBaseVersion++;
                    cur.sunRimDirty = true;
                }
                break;
            }
            case RenderCommandType::Cmd_DepthMask:
            {
                const auto &c = *reinterpret_cast<const DepthMaskCmd *>(cmd);
                cmd += sizeof(c);
                cur.depthWriteEnabled = c.writeEnabled;
                break;
            }
            case RenderCommandType::Cmd_SetColorMask:
            {
                const auto &c = *reinterpret_cast<const SetColorMaskCmd *>(cmd);
                cmd += sizeof(c);
                cur.state.colorMask = c.mask;
                break;
            }
            case RenderCommandType::Cmd_SetColor:
            {
                const auto &c = *reinterpret_cast<const SetColorCmd *>(cmd);
                cmd += sizeof(c);
                cur.state.color = c.color;
                break;
            }
            case RenderCommandType::Cmd_SetClearColor:
            {
                const auto &c = *reinterpret_cast<const SetClearColorCmd *>(cmd);
                cmd += sizeof(c);
                cur.state.clearColor = c.color;
                break;
            }
            case RenderCommandType::Cmd_SetColorPalette:
            {
                const auto &c = *reinterpret_cast<const SetColorPaletteCmd *>(cmd);
                cmd += sizeof(c);
                memcpy(cur.state.currentColors, c.palette, sizeof(cur.state.currentColors));
                for (int i = 0; i < 32; ++i)
                {
                    cur.palette4[i][0] = c.palette[i * 3 + 0];
                    cur.palette4[i][1] = c.palette[i * 3 + 1];
                    cur.palette4[i][2] = c.palette[i * 3 + 2];
                    cur.palette4[i][3] = 1.0f;
                }
                cur.state.paletteVersion++;
                cur.paletteVersion++;
                break;
            }
            case RenderCommandType::Cmd_SetCircleTrans:
            {
                const auto &c = *reinterpret_cast<const SetCircleTransCmd *>(cmd);
                cmd += sizeof(c);
                const float scale = (cur.state.viewport.scale != 0.0f) ? cur.state.viewport.scale : 1.0f;
                const float ps = hd2d_pixel_scale_clamp(cur.state.pixelScale);
                const float nx = (c.x - float(cur.state.viewport.left)) * scale * ps;
                const float ny = (c.y - float(cur.state.viewport.top)) * scale * ps;
                const float nr = c.radius * ps;
                if (cur.state.circleTrans[0] != nx || cur.state.circleTrans[1] != ny ||
                    cur.state.circleTrans[2] != nr)
                {
                    cur.state.circleTrans[0] = nx;
                    cur.state.circleTrans[1] = ny;
                    cur.state.circleTrans[2] = nr;
                    cur.fragBaseVersion++;
                }
                break;
            }
            case RenderCommandType::Cmd_SetViewParams:
            {
                const auto &c = *reinterpret_cast<const SetViewParamsCmd *>(cmd);
                cmd += sizeof(c);
                cur.UpdateViewParams(c);
                break;
            }
            case RenderCommandType::Cmd_SetModelViewTranslation:
            {
                const auto &c = *reinterpret_cast<const SetModelViewTranslationCmd *>(cmd);
                cmd += sizeof(c);
                cur.state.modelTranslation.rgb[0] += c.pos[0];
                cur.state.modelTranslation.rgb[1] += c.pos[1];
                cur.state.modelTranslation.rgb[2] += c.pos[2];
                break;
            }
            case RenderCommandType::Cmd_SetScissor:
            {
                const auto &c = *reinterpret_cast<const SetScissorCmd *>(cmd);
                cmd += sizeof(c);
                cur.UpdateScissor(true, c.x, c.y, c.width, c.height);
                break;
            }
            case RenderCommandType::Cmd_DisableScissor:
            {
                cmd += sizeof(DisableScissorCmd);
                cur.UpdateScissor(false, 0, 0, 0, 0);
                break;
            }
            case RenderCommandType::Cmd_ShaderUniform:
            {
                cmd += sizeof(ShaderUniformCmd);
                break;
            }
            case RenderCommandType::Cmd_ShaderLargeUniform:
            {
                cmd += sizeof(ShaderLargeUniformCmd);
                break;
            }
            case RenderCommandType::Cmd_ShaderPipeline:
            {
                cmd += sizeof(ShaderPipelineCmd);
                break;
            }
            case RenderCommandType::Cmd_DisableShaderPipeline:
            {
                cmd += sizeof(DisableShaderPipelineCmd);
                break;
            }
            case RenderCommandType::Cmd_GetFrameBufferPixels:
            {
                cmd += sizeof(GetFrameBufferPixelsCmd);
                break;
            }
            case RenderCommandType::Cmd_PushDebugMarker:
            {
                cmd += sizeof(PushDebugMarkerCmd);
                break;
            }
            case RenderCommandType::Cmd_PopDebugMarker:
            {
                cmd += sizeof(PopDebugMarkerCmd);
                break;
            }
            case RenderCommandType::Cmd_CustomPass:
            {
                const auto &c = *reinterpret_cast<const CustomPassCmd *>(cmd);
                cmd += sizeof(c);
                if (c.label != nullptr)
                {
                    if (strcmp(c.label, "HD2D_SetWorldViewParams") == 0 && c.userData != nullptr)
                    {
                        const auto *args =
                            static_cast<const HD2DWorldViewDispatchArgs *>(c.userData);
                        const HD2DFrameDesc &desc = args->desc;
                        if (desc.viewportWidth > 0 && desc.viewportHeight > 0 &&
                            cur.activeTargetW > 0u && cur.activeTargetH > 0u)
                        {
                            const int right = desc.viewportX + desc.viewportWidth;
                            const int neededH = desc.viewportY + desc.viewportHeight;
                            const float scale = (desc.sceneScale != 0.0f) ? desc.sceneScale : 1.0f;
                            const float scaledRight = float(right) * scale;
                            const float scaledLeft =
                                float(desc.viewportX) * scale - (scaledRight - float(right));
                            const float scaledBottom = float(neededH) * scale;
                            const float scaledTop =
                                float(desc.viewportY) * scale - (scaledBottom - float(neededH));

                            cur.projection = glm::orthoZO(
                                scaledLeft,
                                scaledRight,
                                scaledBottom,
                                scaledTop,
                                float(args->nearZ),
                                float(args->farZ));
                            cur.state.viewport.left = desc.viewportX;
                            cur.state.viewport.right = right;
                            cur.state.viewport.bottom = 0;
                            cur.state.viewport.top = desc.viewportY;
                            cur.state.viewport.nearZ = args->nearZ;
                            cur.state.viewport.farZ = args->farZ;
                            cur.state.viewport.sceneHeight = desc.viewportHeight;
                            cur.state.viewport.scale = scale;
                            cur.state.viewport.proj_flipped_y = false;
                            cur.state.pixelScale =
                                desc.usePhysicalRes ? hd2d_pixel_scale_clamp(desc.pixelScale) : 1.0f;
                            cur.viewport.x = 0.0f;
                            cur.viewport.y = 0.0f;
                            cur.viewport.w = float(cur.activeTargetW);
                            cur.viewport.h = float(cur.activeTargetH);
                            cur.viewport.min_depth = 0.0f;
                            cur.viewport.max_depth = 1.0f;
                            cur.state.viewportUniform[0] = 0.0f;
                            cur.state.viewportUniform[1] = 0.0f;
                            cur.projVersion++;
                            cur.vpVersion++;
                            cur.fragBaseVersion++;
                        }
                        cur.pass1bCamFracX = 0.0f;
                        cur.pass1bCamFracY = 0.0f;
                    }
                    else if (strcmp(c.label, "MOD018_Pass1bCamFrac") == 0 && c.userData != nullptr)
                    {
                        const float *frac = static_cast<const float *>(c.userData);
                        cur.pass1bCamFracX = frac[0];
                        cur.pass1bCamFracY = frac[1];
                    }
                    else if (strcmp(c.label, "HD2D_Pass1b_GPU") == 0 && c.userData != nullptr)
                    {
                        const auto *sc = static_cast<const HD2DGpuSceneContext *>(c.userData);
                        HD2DGpuPipelines_SetSceneContext(*sc);
                        HD2DGpuPipelines_StagePass1b(
                            cur.state.modelTranslation[0] + cur.pass1bCamFracX,
                            cur.state.modelTranslation[1] + cur.pass1bCamFracY);

                        GPUPassRecord rec = {};
                        rec.action = GPUPassAction::HD2D_Pass1b;
                        rec.framebuffer = cur.activeFb;
                        s_exec.passes.push_back(rec);
                        cur.currentPassIdx = -1;
                        HD2DShadows_SetPass1cRimActive(true);
                        cur.fragBaseVersion++;
                        cur.sunRimDirty = true;
                    }
                    else if (strcmp(c.label, "HD2D_LightPass_GPU") == 0 && c.userData != nullptr)
                    {
                        const auto *sc = static_cast<const HD2DGpuSceneContext *>(c.userData);
                        HD2DGpuPipelines_SetSceneContext(*sc);
                        HD2DGpuPipelines_StageLightPass();

                        GPUPassRecord rec = {};
                        rec.action = GPUPassAction::HD2D_LightPass;
                        rec.framebuffer = RENDER_FRAMEBUFFER_INVALID;
                        s_exec.passes.push_back(rec);
                        cur.currentPassIdx = -1;
                    }
                    else if (strcmp(c.label, "HD2D_Particles_GPU") == 0 && c.userData != nullptr)
                    {
                        const auto *sc = static_cast<const HD2DGpuSceneContext *>(c.userData);
                        HD2DGpuPipelines_SetSceneContext(*sc);
                        HD2DGpuPipelines_StageParticles();

                        GPUPassRecord rec = {};
                        rec.action = GPUPassAction::HD2D_Particles;
                        rec.framebuffer = cur.activeFb;
                        s_exec.passes.push_back(rec);
                        cur.currentPassIdx = -1;
                    }
                    else if (strcmp(c.label, "HD2D_Composite_GPU") == 0 && c.userData != nullptr)
                    {
                        HD2DShadows_SetPass1cRimActive(false);
                        cur.fragBaseVersion++;
                        cur.sunRimDirty = true;
                        const auto *args =
                            static_cast<const HD2DGpuCompositeDispatchArgs *>(c.userData);
                        if (args->sceneCtx != nullptr)
                        {
                            s_exec.compositeCtx = *args->sceneCtx;
                            HD2DGpuPipelines_SetSceneContext(s_exec.compositeCtx);

                            GPUPassRecord rec = {};
                            rec.action = GPUPassAction::HD2D_Composite;
                            rec.framebuffer = args->sceneFbHandle;
                            s_exec.passes.push_back(rec);
                            cur.currentPassIdx = -1;
                        }
                    }
                }
                break;
            }
            default:
            {
                // Unknown command type: abort parse safely to prevent out-of-bounds read.
                return;
            }
        }
    }

    HD2DShadows_SetPass1cRimActive(false);

    // Ensure at least one swapchain Draws pass exists AFTER any HD2D_Composite so
    // the frame always presents cleanly and SwapchainOverlayHook (ImGui) runs on top.
    bool hasSwapchainDrawsPass = false;
    bool hasComposite = false;
    int lastCompositeIdx = -1;
    int lastSwapchainDrawsIdx = -1;
    for (int i = 0; i < int(s_exec.passes.size()); ++i)
    {
        const GPUPassRecord &p = s_exec.passes[size_t(i)];
        if (p.action == GPUPassAction::HD2D_Composite)
        {
            hasComposite = true;
            lastCompositeIdx = i;
        }
        else if (p.action == GPUPassAction::Draws &&
                 (p.framebuffer == RENDER_FRAMEBUFFER_INVALID || p.framebuffer == 0u))
        {
            hasSwapchainDrawsPass = true;
            lastSwapchainDrawsIdx = i;
        }
    }
    if (!hasSwapchainDrawsPass || (hasComposite && lastSwapchainDrawsIdx < lastCompositeIdx))
    {
        GPUPassRecord fallbackPass = {};
        fallbackPass.action = GPUPassAction::Draws;
        fallbackPass.framebuffer = RENDER_FRAMEBUFFER_INVALID;
        fallbackPass.clearColor = !hasComposite;
        fallbackPass.clearDepth = !hasComposite;
        fallbackPass.clearStencil = !hasComposite;
        fallbackPass.clearRGBA[0] = cur.state.clearColor[0];
        fallbackPass.clearRGBA[1] = cur.state.clearColor[1];
        fallbackPass.clearRGBA[2] = cur.state.clearColor[2];
        fallbackPass.clearRGBA[3] = cur.state.clearColor[3];
        fallbackPass.firstBatch = uint32_t(s_exec.batches.size());
        fallbackPass.batchCount = 0;
        s_exec.passes.push_back(fallbackPass);
    }
}

static void WarmUpCommonPipelines()
{
    const SDL_GPUTextureFormat swapFmt = RenderGPUDevice_GetSwapchainFormat();
    const bool hasDs = true;

    // 1. Opaque triangles (swapchain)
    PipelineKey kOpaque = {};
    kOpaque.colorFormat = uint8_t(swapFmt);
    kOpaque.hasDepthStencil = hasDs ? 1u : 0u;
    kOpaque.primitiveType = uint8_t(SDL_GPU_PRIMITIVETYPE_TRIANGLELIST);
    kOpaque.depthFunc = uint8_t(DepthFunc::DepthFunc_AlwaysPass);
    kOpaque.stencilFunc = uint8_t(StencilFunc::StencilFunc_AlwaysPass);
    kOpaque.stencilFail = uint8_t(StencilOp::StencilOp_Keep);
    kOpaque.stencilDepthFail = uint8_t(StencilOp::StencilOp_Keep);
    kOpaque.stencilPass = uint8_t(StencilOp::StencilOp_Keep);
    kOpaque.stencilMask = 0xFFu;
    kOpaque.colorMask = uint8_t(ColorMask::ColorMask_All);
    (void)GetOrCreatePipeline(kOpaque);

    // 2. Alpha-blended triangles (swapchain)
    PipelineKey kBlend = kOpaque;
    kBlend.blendEnabled = 1u;
    kBlend.blendSrc = uint8_t(BlendFactor::BlendFactor_SrcAlpha);
    kBlend.blendDst = uint8_t(BlendFactor::BlendFactor_OneMinusSrcAlpha);
    kBlend.blendEq = uint8_t(BlendEquation::BlendEquation_Add);
    (void)GetOrCreatePipeline(kBlend);

    // 3. Alpha-blended lines (swapchain)
    PipelineKey kLines = kBlend;
    kLines.primitiveType = uint8_t(SDL_GPU_PRIMITIVETYPE_LINELIST);
    (void)GetOrCreatePipeline(kLines);
}

static bool SubmitPendingFrame()
{
    SDL_GPUDevice *device = RenderGPUDevice_GetDevice();
    SDL_Window *window = RenderGPUDevice_GetWindow();
    if (device == nullptr || window == nullptr)
    {
        return false;
    }

    static const bool fpsLogEnabled = getenv("XUO_FPS_LOG") != nullptr;
    static const uint64_t perfFreq = SDL_GetPerformanceFrequency();

    SDL_GPUCommandBuffer *cmdBuf = SDL_AcquireGPUCommandBuffer(device);
    if (cmdBuf == nullptr)
    {
        Error(Renderer, "SDL_GPU: SDL_AcquireGPUCommandBuffer failed: %s", SDL_GetError());
        return false;
    }

    // Acquire swapchain texture; measure blocking wait time separately for XUO_FPS_LOG CPU accuracy.
    SDL_GPUTexture *swapchainTex = nullptr;
    Uint32 swapchainW = 0;
    Uint32 swapchainH = 0;
    const uint64_t acquireStart = fpsLogEnabled ? SDL_GetPerformanceCounter() : 0;
    const bool acquiredOk = SDL_WaitAndAcquireGPUSwapchainTexture(
        cmdBuf, window, &swapchainTex, &swapchainW, &swapchainH);
    if (fpsLogEnabled && perfFreq > 0)
    {
        const uint64_t acquireEnd = SDL_GetPerformanceCounter();
        if (acquireEnd >= acquireStart)
        {
            RenderGPUDevice_AddSwapWaitMs(
                double(acquireEnd - acquireStart) * 1000.0 / double(perfFreq));
        }
    }

    // ADR-001b §3.2: Minimized / occluded window yields nullptr swapchain texture.
    if (!acquiredOk || swapchainTex == nullptr)
    {
        if (RenderGPUDevice_HasPendingCopies())
        {
            SDL_GPUCopyPass *copyPass = SDL_BeginGPUCopyPass(cmdBuf);
            if (copyPass != nullptr)
            {
                RenderGPUDevice_FlushPendingCopies(copyPass);
                SDL_EndGPUCopyPass(copyPass);
            }
            SDL_SubmitGPUCommandBuffer(cmdBuf);
        }
        else
        {
            SDL_CancelGPUCommandBuffer(cmdBuf);
        }
        return true;
    }

    if (swapchainW == 0u || swapchainH == 0u)
    {
        if (RenderGPUDevice_HasPendingCopies())
        {
            SDL_GPUCopyPass *copyPass = SDL_BeginGPUCopyPass(cmdBuf);
            if (copyPass != nullptr)
            {
                RenderGPUDevice_FlushPendingCopies(copyPass);
                SDL_EndGPUCopyPass(copyPass);
            }
        }
        SDL_SubmitGPUCommandBuffer(cmdBuf);
        return true;
    }

    RenderGPUDevice_EnsureSwapchainDepthStencil(swapchainW, swapchainH);
    RenderGPUDevice_SetActiveFrameState(cmdBuf, swapchainTex, swapchainW, swapchainH);

    // -----------------------------------------------------------------------
    // PHASE 1: Explicit Copy Pass (STRICTLY BEFORE any SDL_GPURenderPass!)
    // -----------------------------------------------------------------------
    SDL_GPUBuffer *frameVertexBuffer = nullptr;
    const bool needCopyPass = RenderGPUDevice_HasPendingCopies() || !s_exec.vertices.empty() ||
                              HD2DGpuPipelines_HasStagedVertices();
    if (needCopyPass)
    {
        SDL_GPUCopyPass *copyPass = SDL_BeginGPUCopyPass(cmdBuf);
        if (copyPass != nullptr)
        {
            RenderGPUDevice_FlushPendingCopies(copyPass);
            if (!s_exec.vertices.empty())
            {
                const uint32_t vbBytes =
                    uint32_t(s_exec.vertices.size() * sizeof(GenericVertex));
                frameVertexBuffer = RenderGPUDevice_UploadFrameVertices(
                    copyPass, s_exec.vertices.data(), vbBytes);
            }
            HD2DGpuPipelines_UploadStagedVertices(copyPass);
            SDL_EndGPUCopyPass(copyPass);
        }
    }

    // Pre-render pass hook seam (MOD-030 ImGui_ImplSDLGPU3_PrepareDrawData — runs with THIS
    // frame's ImDrawData* strictly BEFORE any swapchain render pass!)
    RenderGPUDevice_InvokePreRenderPassHook(cmdBuf);

    // Optional HD-2D world hook seam
    RenderGPUDevice_InvokeHD2DWorldHook(cmdBuf);

    // -----------------------------------------------------------------------
    // PHASE 2: Render Pass(es)
    // -----------------------------------------------------------------------
    int lastSwapchainPassIdx = -1;
    for (int i = int(s_exec.passes.size()) - 1; i >= 0; --i)
    {
        const GPUPassRecord &p = s_exec.passes[size_t(i)];
        if (p.action == GPUPassAction::Draws &&
            (p.framebuffer == RENDER_FRAMEBUFFER_INVALID || p.framebuffer == 0u))
        {
            lastSwapchainPassIdx = i;
            break;
        }
    }

    SDL_GPUSampler *nearestSampler = RenderGPUDevice_GetNearestSampler();
    SDL_GPUSampler *linearSampler = RenderGPUDevice_GetLinearSampler();
    SDL_GPUTexture *defaultTex2D = RenderGPUDevice_GetDefaultTexture2D();
    SDL_GPUTexture *whiteTex2D = RenderGPUDevice_GetWhiteTexture2D();
    SDL_GPUTexture *dummyTexArr = RenderGPUDevice_GetDummyTexture2DArray();

    bool swapchainClearedOnce = false;
    bool swapchainDepthClearedOnce = false;
    bool swapchainStencilClearedOnce = false;
    RenderGPUDevice_GetSwapchainCleared(
        &swapchainClearedOnce, &swapchainDepthClearedOnce, &swapchainStencilClearedOnce);

    for (size_t pIdx = 0; pIdx < s_exec.passes.size(); ++pIdx)
    {
        const GPUPassRecord &passRec = s_exec.passes[pIdx];

        if (passRec.action == GPUPassAction::HD2D_Pass1b)
        {
            HD2DGpuPipelines_ExecutePass1b(cmdBuf, passRec.framebuffer);
            continue;
        }
        if (passRec.action == GPUPassAction::HD2D_LightPass)
        {
            HD2DGpuPipelines_ExecuteLightPass(cmdBuf);
            continue;
        }
        if (passRec.action == GPUPassAction::HD2D_Particles)
        {
            HD2DGpuPipelines_ExecuteParticles(cmdBuf, passRec.framebuffer);
            continue;
        }
        if (passRec.action == GPUPassAction::HD2D_Composite)
        {
            HD2DGpuPipelines_ExecutePostAndComposite(
                cmdBuf,
                passRec.framebuffer,
                swapchainTex,
                RenderGPUDevice_GetSwapchainDepthStencilTexture(),
                swapchainW,
                swapchainH,
                s_exec.compositeCtx);
            RenderGPUDevice_GetSwapchainCleared(
                &swapchainClearedOnce, &swapchainDepthClearedOnce, &swapchainStencilClearedOnce);
            continue;
        }

        const bool isSwapchain = (passRec.framebuffer == RENDER_FRAMEBUFFER_INVALID ||
                                  passRec.framebuffer == 0u);

        SDL_GPUTexture *colorTex = nullptr;
        SDL_GPUTexture *dsTex = nullptr;
        uint32_t targetW = 0;
        uint32_t targetH = 0;

        if (isSwapchain)
        {
            colorTex = swapchainTex;
            dsTex = RenderGPUDevice_GetSwapchainDepthStencilTexture();
            targetW = swapchainW;
            targetH = swapchainH;
        }
        else
        {
            RenderGPUFramebufferInfo fbInfo = {};
            if (!RenderGPUDevice_GetFramebufferInfo(passRec.framebuffer, &fbInfo))
            {
                continue;
            }
            colorTex = fbInfo.colorTexture;
            dsTex = fbInfo.depthStencilTexture;
            targetW = fbInfo.width;
            targetH = fbInfo.height;
        }

        SDL_GPUColorTargetInfo colorTarget = {};
        colorTarget.texture = colorTex;
        colorTarget.mip_level = 0;
        colorTarget.layer_or_depth_plane = 0;
        colorTarget.clear_color.r = passRec.clearRGBA[0];
        colorTarget.clear_color.g = passRec.clearRGBA[1];
        colorTarget.clear_color.b = passRec.clearRGBA[2];
        colorTarget.clear_color.a = passRec.clearRGBA[3];
        if (passRec.clearColor || (isSwapchain && !swapchainClearedOnce))
        {
            colorTarget.load_op = SDL_GPU_LOADOP_CLEAR;
            if (isSwapchain)
            {
                swapchainClearedOnce = true;
            }
        }
        else
        {
            colorTarget.load_op = SDL_GPU_LOADOP_LOAD;
        }
        colorTarget.store_op = SDL_GPU_STOREOP_STORE;
        colorTarget.cycle = false;

        SDL_GPUDepthStencilTargetInfo dsTarget = {};
        const SDL_GPUDepthStencilTargetInfo *dsTargetPtr = nullptr;
        if (dsTex != nullptr)
        {
            dsTarget.texture = dsTex;
            dsTarget.clear_depth = 1.0f;
            dsTarget.clear_stencil = 0;
            if (passRec.clearDepth || (isSwapchain && !swapchainDepthClearedOnce))
            {
                dsTarget.load_op = SDL_GPU_LOADOP_CLEAR;
                if (isSwapchain)
                {
                    swapchainDepthClearedOnce = true;
                }
            }
            else
            {
                dsTarget.load_op = SDL_GPU_LOADOP_LOAD;
            }
            dsTarget.store_op = SDL_GPU_STOREOP_STORE;
            if (passRec.clearStencil || (isSwapchain && !swapchainStencilClearedOnce))
            {
                dsTarget.stencil_load_op = SDL_GPU_LOADOP_CLEAR;
                if (isSwapchain)
                {
                    swapchainStencilClearedOnce = true;
                }
            }
            else
            {
                dsTarget.stencil_load_op = SDL_GPU_LOADOP_LOAD;
            }
            dsTarget.stencil_store_op = SDL_GPU_STOREOP_STORE;
            dsTarget.cycle = false;
            dsTargetPtr = &dsTarget;
        }

        if (isSwapchain)
        {
            RenderGPUDevice_MarkSwapchainCleared(
                swapchainClearedOnce, swapchainDepthClearedOnce, swapchainStencilClearedOnce);
        }

        SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmdBuf, &colorTarget, 1, dsTargetPtr);
        if (pass == nullptr)
        {
            Error(Renderer, "SDL_GPU: SDL_BeginGPURenderPass failed: %s", SDL_GetError());
            continue;
        }

        if (frameVertexBuffer != nullptr && passRec.batchCount > 0u)
        {
            SDL_GPUBufferBinding vbBind = {};
            vbBind.buffer = frameVertexBuffer;
            vbBind.offset = 0;
            SDL_BindGPUVertexBuffers(pass, 0, &vbBind, 1);

            SDL_GPUGraphicsPipeline *boundPipeline = nullptr;
            SDL_GPUTexture *boundTex0 = nullptr;
            SDL_GPUSampler *boundSamp0 = nullptr;
            SDL_GPUTexture *boundTex1 = nullptr;
            SDL_GPUSampler *boundSamp1 = nullptr;
            SDL_GPUTexture *boundTex2 = nullptr;
            SDL_GPUTexture *boundTex3 = nullptr;
            bool hasViewport = false;
            SDL_GPUViewport boundVp = {};
            bool hasScissor = false;
            SDL_Rect boundScissor = {};
            uint32_t boundVUniformId = 0u;
            uint32_t boundFUniformId = 0u;
            bool hasLastTexResolve = false;
            bool lastResolveUseArray = false;
            texture_handle_t lastResolveHandle = RENDER_TEXTUREHANDLE_INVALID;
            uint8_t lastResolveWrapMode = 0u;
            int boundStencilRef = -1;

            const SDL_Rect fullTargetScissor = { 0, 0, int(targetW), int(targetH) };

            for (uint32_t b = 0; b < passRec.batchCount; ++b)
            {
                const GPUDrawBatch &batch = s_exec.batches[size_t(passRec.firstBatch + b)];
                SDL_GPUGraphicsPipeline *pip = GetOrCreatePipeline(batch.pipelineKey);
                if (pip == nullptr)
                {
                    continue;
                }

                if (pip != boundPipeline)
                {
                    SDL_BindGPUGraphicsPipeline(pass, pip);
                    boundPipeline = pip;
                    g_frameStats.stateChanges++;
                }

                if (!hasViewport || memcmp(&boundVp, &batch.viewport, sizeof(boundVp)) != 0)
                {
                    SDL_SetGPUViewport(pass, &batch.viewport);
                    boundVp = batch.viewport;
                    hasViewport = true;
                }

                SDL_Rect desiredScissor =
                    batch.scissorEnabled ? batch.scissor : fullTargetScissor;
                if (desiredScissor.x < 0)
                {
                    desiredScissor.w += desiredScissor.x;
                    desiredScissor.x = 0;
                }
                if (desiredScissor.y < 0)
                {
                    desiredScissor.h += desiredScissor.y;
                    desiredScissor.y = 0;
                }
                if (desiredScissor.x >= int(targetW) || desiredScissor.y >= int(targetH) ||
                    desiredScissor.w <= 0 || desiredScissor.h <= 0)
                {
                    continue;
                }
                if (desiredScissor.x + desiredScissor.w > int(targetW))
                {
                    desiredScissor.w = int(targetW) - desiredScissor.x;
                }
                if (desiredScissor.y + desiredScissor.h > int(targetH))
                {
                    desiredScissor.h = int(targetH) - desiredScissor.y;
                }
                if (!hasScissor || memcmp(&boundScissor, &desiredScissor, sizeof(boundScissor)) != 0)
                {
                    SDL_SetGPUScissor(pass, &desiredScissor);
                    boundScissor = desiredScissor;
                    hasScissor = true;
                }

                if (batch.pipelineKey.stencilEnabled != 0 &&
                    boundStencilRef != int(batch.stencilRef))
                {
                    SDL_SetGPUStencilReference(pass, batch.stencilRef);
                    boundStencilRef = int(batch.stencilRef);
                }

                // Resolve texture bindings (skip redundant lookups when handle unchanged)
                const texture_handle_t batchTexHandle =
                    batch.useArray ? batch.texArray : batch.tex2D;
                if (!hasLastTexResolve || lastResolveUseArray != batch.useArray ||
                    lastResolveHandle != batchTexHandle ||
                    (!batch.useArray && lastResolveWrapMode != batch.wrapMode))
                {
                    SDL_GPUTexture *tex0 = whiteTex2D;
                    SDL_GPUSampler *samp0 = nearestSampler;
                    SDL_GPUTexture *tex1 = dummyTexArr;
                    SDL_GPUSampler *samp1 = nearestSampler;
                    SDL_GPUTexture *tex2 = dummyTexArr;
                    SDL_GPUTexture *tex3 = dummyTexArr;

                    if (batch.useArray)
                    {
                        RenderGPUTextureInfo arrInfo = {};
                        if (RenderGPUDevice_GetTextureInfo(batch.texArray, &arrInfo) &&
                            arrInfo.type == SDL_GPU_TEXTURETYPE_2D_ARRAY &&
                            arrInfo.texture != nullptr)
                        {
                            tex1 = arrInfo.texture;
                            samp1 = arrInfo.linearFilter ? linearSampler : nearestSampler;
                        }
                        if (s_exec.worldSamplerCount >= 4u)
                        {
                            texture_handle_t normH = RENDER_TEXTUREHANDLE_INVALID;
                            texture_handle_t emisH = RENDER_TEXTUREHANDLE_INVALID;
                            RenderGPUDevice_GetPairedMaterialArrays(batch.texArray, normH, emisH);
                            RenderGPUTextureInfo nInfo = {};
                            RenderGPUTextureInfo eInfo = {};
                            if (RenderGPUDevice_GetTextureInfo(normH, &nInfo) &&
                                nInfo.type == SDL_GPU_TEXTURETYPE_2D_ARRAY &&
                                nInfo.texture != nullptr)
                            {
                                tex2 = nInfo.texture;
                            }
                            if (RenderGPUDevice_GetTextureInfo(emisH, &eInfo) &&
                                eInfo.type == SDL_GPU_TEXTURETYPE_2D_ARRAY &&
                                eInfo.texture != nullptr)
                            {
                                tex3 = eInfo.texture;
                            }
                        }
                    }
                    else
                    {
                        RenderGPUTextureInfo tInfo = {};
                        if (RenderGPUDevice_GetTextureInfo(batch.tex2D, &tInfo) &&
                            tInfo.type == SDL_GPU_TEXTURETYPE_2D && tInfo.texture != nullptr)
                        {
                            tex0 = tInfo.texture;
                            samp0 = RenderGPUDevice_GetSampler(
                                tInfo.linearFilter,
                                (batch.wrapMode & 1u) != 0u,
                                (batch.wrapMode & 2u) != 0u);
                        }
                        else
                        {
                            tex0 = defaultTex2D;
                            samp0 = nearestSampler;
                        }
                    }

                    hasLastTexResolve = true;
                    lastResolveUseArray = batch.useArray;
                    lastResolveHandle = batchTexHandle;
                    lastResolveWrapMode = batch.useArray ? 0u : batch.wrapMode;

                    if (tex0 != boundTex0 || samp0 != boundSamp0 || tex1 != boundTex1 ||
                        samp1 != boundSamp1 || tex2 != boundTex2 || tex3 != boundTex3)
                    {
                        SDL_GPUTextureSamplerBinding bindings[4] = {};
                        bindings[0].texture = tex0;
                        bindings[0].sampler = samp0;
                        bindings[1].texture = tex1;
                        bindings[1].sampler = samp1;
                        bindings[2].texture = tex2;
                        bindings[2].sampler = samp1;
                        bindings[3].texture = tex3;
                        bindings[3].sampler = samp1;
                        SDL_BindGPUFragmentSamplers(pass, 0, bindings, s_exec.worldSamplerCount);
                        boundTex0 = tex0;
                        boundSamp0 = samp0;
                        boundTex1 = tex1;
                        boundSamp1 = samp1;
                        boundTex2 = tex2;
                        boundTex3 = tex3;
                        g_frameStats.textureBinds++;
                    }
                }

                if (boundVUniformId == 0u || boundVUniformId != batch.vUniformId)
                {
                    SDL_PushGPUVertexUniformData(
                        cmdBuf, 0, &batch.vUniforms, sizeof(batch.vUniforms));
                    boundVUniformId = batch.vUniformId;
                }

                if (boundFUniformId == 0u || boundFUniformId != batch.fUniformId)
                {
                    SDL_PushGPUFragmentUniformData(
                        cmdBuf, 0, &batch.fUniforms, sizeof(batch.fUniforms));
                    boundFUniformId = batch.fUniformId;
                }

                SDL_DrawGPUPrimitives(pass, batch.vertexCount, 1, batch.firstVertex, 0);
                g_frameStats.drawCalls++;
                if (batch.mergedQuads > 0u)
                {
                    g_frameStats.batchFlushes++;
                    g_frameStats.batchedQuads += batch.mergedQuads;
                }
            }
        }

        if (isSwapchain && int(pIdx) == lastSwapchainPassIdx)
        {
            RenderGPUDevice_InvokeSwapchainOverlayHook(cmdBuf, pass, swapchainW, swapchainH);
        }

        SDL_EndGPURenderPass(pass);
    }

    const bool submitted = SDL_SubmitGPUCommandBuffer(cmdBuf);
    RenderGPUDevice_ClearActiveFrameState();

    if (!submitted)
    {
        Error(Renderer, "SDL_GPU: SDL_SubmitGPUCommandBuffer failed: %s", SDL_GetError());
        return false;
    }
    return true;
}

} // namespace

bool RenderGPUExecute_Init()
{
    if (s_exec.initialized)
    {
        return true;
    }

    SDL_GPUDevice *device = RenderGPUDevice_GetDevice();
    if (device == nullptr)
    {
        return false;
    }

    // Prefer offline-compiled Metal library world shaders (MOD-030: zero runtime compile stutter
    // + _n/_e material array seam), falling back to inline MSL only if metallib is unavailable.
    s_exec.worldUsesMetallib = false;
    s_exec.worldSamplerCount = 2;
    if (HD2DGpuPipelines_Init() && HD2DGpuPipelines_GetWorldVertexShader() != nullptr &&
        HD2DGpuPipelines_GetWorldFragmentShader() != nullptr)
    {
        s_exec.vsClassic = HD2DGpuPipelines_GetWorldVertexShader();
        s_exec.fsClassic = HD2DGpuPipelines_GetWorldFragmentShader();
        s_exec.worldUsesMetallib = true;
        s_exec.worldSamplerCount = 4;
    }
    else
    {
        const SDL_GPUShaderFormat supported = SDL_GetGPUShaderFormats(device);
        if ((supported & SDL_GPU_SHADERFORMAT_MSL) == 0u)
        {
            Error(Renderer, "SDL_GPU: device does not support MSL shaders (formats=0x%x)", supported);
            return false;
        }

        SDL_GPUShaderCreateInfo vsInfo = {};
        vsInfo.code = reinterpret_cast<const Uint8 *>(kClassicMslVertex);
        vsInfo.code_size = strlen(kClassicMslVertex);
        vsInfo.entrypoint = "vs_main";
        vsInfo.format = SDL_GPU_SHADERFORMAT_MSL;
        vsInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
        vsInfo.num_samplers = 0;
        vsInfo.num_storage_textures = 0;
        vsInfo.num_storage_buffers = 0;
        vsInfo.num_uniform_buffers = 1;
        s_exec.vsClassic = SDL_CreateGPUShader(device, &vsInfo);
        if (s_exec.vsClassic == nullptr)
        {
            Error(Renderer, "SDL_GPU: failed to compile classic MSL vertex shader: %s", SDL_GetError());
            return false;
        }

        SDL_GPUShaderCreateInfo fsInfo = {};
        fsInfo.code = reinterpret_cast<const Uint8 *>(kClassicMslFragment);
        fsInfo.code_size = strlen(kClassicMslFragment);
        fsInfo.entrypoint = "fs_main";
        fsInfo.format = SDL_GPU_SHADERFORMAT_MSL;
        fsInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
        fsInfo.num_samplers = 2;
        fsInfo.num_storage_textures = 0;
        fsInfo.num_storage_buffers = 0;
        fsInfo.num_uniform_buffers = 1;
        s_exec.fsClassic = SDL_CreateGPUShader(device, &fsInfo);
        if (s_exec.fsClassic == nullptr)
        {
            Error(
                Renderer,
                "SDL_GPU: failed to compile classic MSL fragment shader: %s",
                SDL_GetError());
            SDL_ReleaseGPUShader(device, s_exec.vsClassic);
            s_exec.vsClassic = nullptr;
            return false;
        }
    }

    s_exec.vertices.reserve(16384);
    s_exec.batches.reserve(256);
    s_exec.passes.reserve(16);
    WarmUpCommonPipelines();
    if (HD2DPassHost_IsActive())
    {
        HD2DGpuPipelines_WarmUpIfNeeded();
    }

    s_exec.initialized = true;
    s_exec.framePresented = false;
    s_exec.hasPendingFrame = false;
    return true;
}

void RenderGPUExecute_Shutdown()
{
    RenderGPUDevice_SetDeferTextureDestroy(false);
    SDL_GPUDevice *device = RenderGPUDevice_GetDevice();
    if (device != nullptr)
    {
        for (auto &kv : s_exec.pipelines)
        {
            if (kv.second != nullptr)
            {
                SDL_ReleaseGPUGraphicsPipeline(device, kv.second);
            }
        }
        if (!s_exec.worldUsesMetallib)
        {
            if (s_exec.vsClassic != nullptr)
            {
                SDL_ReleaseGPUShader(device, s_exec.vsClassic);
            }
            if (s_exec.fsClassic != nullptr)
            {
                SDL_ReleaseGPUShader(device, s_exec.fsClassic);
            }
        }
    }
    s_exec.pipelines.clear();
    s_exec.vsClassic = nullptr;
    s_exec.fsClassic = nullptr;
    s_exec.worldUsesMetallib = false;
    s_exec.worldSamplerCount = 2;
    s_exec.vertices.clear();
    s_exec.batches.clear();
    s_exec.passes.clear();
    s_exec.initialized = false;
    s_exec.framePresented = false;
    s_exec.hasPendingFrame = false;
    HD2DGpuPipelines_Shutdown();
}

bool RenderGPUExecute_ConsumeFramePresented()
{
    if (s_exec.hasPendingFrame)
    {
        s_exec.hasPendingFrame = false;
        const bool ok = SubmitPendingFrame();
        RenderGPUDevice_SetDeferTextureDestroy(false);
        return ok;
    }
    const bool was = s_exec.framePresented;
    s_exec.framePresented = false;
    return was;
}

bool RenderGPUExecute_Execute(RenderCmdList *cmdList)
{
    if (!s_exec.initialized || cmdList == nullptr)
    {
        return false;
    }

    SDL_Window *window = RenderGPUDevice_GetWindow();
    if (window == nullptr)
    {
        return false;
    }

    int pixW = 0;
    int pixH = 0;
    SDL_GetWindowSizeInPixels(window, &pixW, &pixH);
    if (pixW <= 0 || pixH <= 0)
    {
        s_exec.hasPendingFrame = false;
        s_exec.framePresented = false;
        return true;
    }

    const uint32_t swapW = uint32_t(pixW);
    const uint32_t swapH = uint32_t(pixH);
    RenderGPUDevice_EnsureSwapchainDepthStencil(swapW, swapH);
    HD2DGpuPipelines_ResetFrameStaging();

    // Parse & stage all frame draw batches + HD-2D passes on CPU. Actual GPU command-buffer
    // submission runs in RenderGPUExecute_ConsumeFramePresented() (inside Render_SwapBuffers)
    // AFTER AssistantWindow_DrawOverlay() has built THIS frame's ImDrawData*!
    ParseCommandList(cmdList, swapW, swapH);
    s_exec.pendingSwapW = swapW;
    s_exec.pendingSwapH = swapH;
    s_exec.hasPendingFrame = true;
    RenderGPUDevice_SetDeferTextureDestroy(true);
    return true;
}
