// SPDX-License-Identifier: AGPL-3.0-or-later

#include "HD2DGpuPipelines.h"
#include "DioramaAoGiPass.h"
#include "RenderGPUDevice.h"
#include "../HD2DLighting.h"
#include "../HD2DShadows.h"
#include "../HD2DWater.h"
#include "../HD2DTelegraphs.h"
#include "../RenderTexture.h"
#include "../../Network/ModernProtocol.h"
#include "../../Constants.h"
#include <external/gfx/hd2d_particles.h>
#include <external/gfx/hd2d_post_dof.h>
#include <external/gfx/hd2d_post_tonemap.h>
#include <external/gfx/hd2d_upscale.h>
#include <common/logging/logging.h>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/ext/matrix_clip_space.hpp>

#include <SDL3/SDL_timer.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#if defined(XUO_HD2D_HAS_METALLIB)
#include "hd2d_metal_shaders.h"
#endif
#if defined(XUO_DIORAMA_HAS_LIGHTING_METALLIB)
#include "diorama_lighting_metal.h"
#endif
#if defined(XUO_DIORAMA_HAS_PARTICLES_METALLIB)
#include "diorama_particles_metal.h"
#endif
#if defined(XUO_DIORAMA_HAS_FSR1_METALLIB)
#include "diorama_fsr1_metal.h"
#endif
#if defined(XUO_ASSISTANT)
#include "../../Assistant/core/modernconfig.h"
#include "../../Assistant/hud/ModernSettingsHud.h"
#endif

// Implemented in HD2DLighting.cpp (MOD-033 dominant local point light for _n/_e shading)
void HD2DLighting_GetDominantLightUniforms(float outDirAndWeight[4], float outColorAndSpec[4]);

namespace {

constexpr int kMaxBloomMips = 5;

// ---------------------------------------------------------------------------
// Uniform Blocks (byte-exact match to hd2d_world.metal & hd2d_post.metal)
// ---------------------------------------------------------------------------
struct WorldMaterialUniforms
{
    float uDomLightDir[4];   // xyz = dominant local point-light dir, w = weight [0..1]
    float uDomLightColor[4]; // rgb = dominant light color, a = specular relief intensity
    float uMaterialFlags[4]; // x = normalIsDxt5nm, y = emissiveScale, z = active, w = tierBActive
};

struct Pass1bProjUniforms
{
    float uProjection[16];
};

struct ShadowFragUniforms
{
    int32_t uPassMode;
    int32_t _pad0;
    int32_t _pad1;
    int32_t _pad2;
};

struct WaterFragUniforms
{
    int32_t uPassMode;
    float uTime;
    int32_t uPointLightCount;
    int32_t _pad0;
    float uSunDir[4];
    float uSunGlintColor[4];
    float uWaveTint[4];
    float uFoamColor[4];
    float uFresnelParams[4];
    float uPointLightPosRad[16][4];
    float uPointLightColor[16][4];
};

struct TelegraphFragUniforms
{
    int32_t uPassMode;
    float uTime;
    int32_t uPreset;
    int32_t _pad0;
};

struct DofLitHazeUniforms
{
    float uFlags[4];
    float uViewportTiles[4];
    float uMistParams[4];
    float uFocusCenter[4];
};

struct DofBlurUniforms
{
    float uBlurStep[4];
};

struct DofCombineUniforms
{
    float uDofParams[4];
};

struct BloomPrefilterUniforms
{
    float uTexelAndLinear[4];
    float uPrefilterParams[4];
};

struct BloomStepUniforms
{
    float uTexelAndRadius[4];
};

struct TonemapCompositeUniforms
{
    float uCompositeFlags[4];
    float uGradeParams[4];
};

struct UpscaleUniforms
{
    float uSrcAndEq[4];
    float uDstRect[4];
};

struct TierBBlitUniforms
{
    float uEncodeParams[4]; // x = encodeGammaInv22, y = exposureScale, z = compensateLightmap, w = reserved
};

struct DynamicVertexRing
{
    SDL_GPUBuffer *gpuBuffer = nullptr;
    SDL_GPUTransferBuffer *transferBuffer = nullptr;
    uint32_t capacity = 0;

    void Release(SDL_GPUDevice *device)
    {
        if (device != nullptr)
        {
            if (gpuBuffer != nullptr)
            {
                SDL_ReleaseGPUBuffer(device, gpuBuffer);
            }
            if (transferBuffer != nullptr)
            {
                SDL_ReleaseGPUTransferBuffer(device, transferBuffer);
            }
        }
        gpuBuffer = nullptr;
        transferBuffer = nullptr;
        capacity = 0;
    }

    bool EnsureCapacity(SDL_GPUDevice *device, uint32_t requiredBytes)
    {
        if (device == nullptr || requiredBytes == 0u)
        {
            return false;
        }
        if (capacity >= requiredBytes && gpuBuffer != nullptr && transferBuffer != nullptr)
        {
            return true;
        }
        uint32_t newCap = (capacity > 0u) ? capacity : (512u * 1024u);
        while (newCap < requiredBytes)
        {
            if (newCap > (UINT32_MAX / 2u))
            {
                newCap = requiredBytes;
                break;
            }
            newCap *= 2u;
        }

        SDL_GPUBufferCreateInfo bufInfo = {};
        bufInfo.usage = SDL_GPU_BUFFERUSAGE_VERTEX;
        bufInfo.size = newCap;
        SDL_GPUBuffer *newBuf = SDL_CreateGPUBuffer(device, &bufInfo);
        if (newBuf == nullptr)
        {
            Error(Renderer, "HD2DGpuPipelines: SDL_CreateGPUBuffer(%u) failed: %s", newCap, SDL_GetError());
            return false;
        }

        SDL_GPUTransferBufferCreateInfo xferInfo = {};
        xferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        xferInfo.size = newCap;
        SDL_GPUTransferBuffer *newXfer = SDL_CreateGPUTransferBuffer(device, &xferInfo);
        if (newXfer == nullptr)
        {
            SDL_ReleaseGPUBuffer(device, newBuf);
            Error(Renderer, "HD2DGpuPipelines: SDL_CreateGPUTransferBuffer(%u) failed: %s", newCap, SDL_GetError());
            return false;
        }

        Release(device);
        gpuBuffer = newBuf;
        transferBuffer = newXfer;
        capacity = newCap;
        return true;
    }
};

struct BloomMipTarget
{
    SDL_GPUTexture *texture = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
};

struct HD2DGpuState
{
    bool initialized = false;
    bool failed = false;
    bool warmedUp = false;

    // Compiled offline Metal shaders
    SDL_GPUShader *vsWorld = nullptr;
    SDL_GPUShader *fsWorld = nullptr;
    SDL_GPUShader *vsLight = nullptr;
    SDL_GPUShader *fsLight = nullptr;
    SDL_GPUShader *vsShadow = nullptr;
    SDL_GPUShader *fsShadow = nullptr;
    SDL_GPUShader *vsWater = nullptr;
    SDL_GPUShader *fsWater = nullptr;
    SDL_GPUShader *vsTelegraph = nullptr;
    SDL_GPUShader *fsTelegraph = nullptr;
    SDL_GPUShader *vsParticle = nullptr;
    SDL_GPUShader *fsParticle = nullptr;

    SDL_GPUShader *vsFullscreen = nullptr;
    SDL_GPUShader *fsDofLitHaze = nullptr;
    SDL_GPUShader *fsDofBlur = nullptr;
    SDL_GPUShader *fsDofCombine = nullptr;
    SDL_GPUShader *fsBloomPrefilter = nullptr;
    SDL_GPUShader *fsBloomDownsample = nullptr;
    SDL_GPUShader *fsBloomUpsample = nullptr;
    SDL_GPUShader *fsTonemapComposite = nullptr;
    SDL_GPUShader *fsUpscaleNearest = nullptr;
    SDL_GPUShader *fsUpscaleSharpBilinear = nullptr;
    SDL_GPUShader *fsUpscaleMmpx = nullptr;

    // Pipelines targeting Scene FBO (RGBA16F + D32_FLOAT_S8_UINT)
    SDL_GPUGraphicsPipeline *pipLight = nullptr;
    SDL_GPUGraphicsPipeline *pipWater = nullptr;
    SDL_GPUGraphicsPipeline *pipWaterReflect = nullptr;
    SDL_GPUGraphicsPipeline *pipTelegraph = nullptr;
    SDL_GPUGraphicsPipeline *pipShadowDir = nullptr;
    SDL_GPUGraphicsPipeline *pipShadowAo = nullptr;
    SDL_GPUGraphicsPipeline *pipParticleAlpha = nullptr;
    SDL_GPUGraphicsPipeline *pipParticleAdd = nullptr;

    // Pipelines targeting HDR post targets (RGBA16F, no depth-stencil)
    SDL_GPUGraphicsPipeline *pipDofLitHaze = nullptr;
    SDL_GPUGraphicsPipeline *pipDofBlur = nullptr;
    SDL_GPUGraphicsPipeline *pipDofCombine = nullptr;
    SDL_GPUGraphicsPipeline *pipBloomPrefilter = nullptr;
    SDL_GPUGraphicsPipeline *pipBloomDownsample = nullptr;
    SDL_GPUGraphicsPipeline *pipBloomUpsample = nullptr;

    // Pipelines targeting RGBA8 upscale source (no depth-stencil)
    SDL_GPUGraphicsPipeline *pipTonemapToLdr = nullptr;

    // Pipelines targeting Swapchain (swapchainFormat + swapchain depth-stencil)
    SDL_GPUTextureFormat cachedSwapchainFormat = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUGraphicsPipeline *pipTonemapToSwapchain = nullptr;
    SDL_GPUGraphicsPipeline *pipUpscaleNearest = nullptr;
    SDL_GPUGraphicsPipeline *pipUpscaleSharpBilinear = nullptr;
    SDL_GPUGraphicsPipeline *pipUpscaleMmpx = nullptr;

    // Persistent offscreen render targets (resized on scene size change)
    uint32_t targetSceneW = 0;
    uint32_t targetSceneH = 0;
    SDL_GPUTexture *lightmapTex = nullptr;
    uint32_t lightmapW = 0;
    uint32_t lightmapH = 0;

    SDL_GPUTexture *dofLitTex = nullptr;
    SDL_GPUTexture *dofOutTex = nullptr;
    SDL_GPUTexture *dofBlurA = nullptr;
    SDL_GPUTexture *dofBlurB = nullptr;
    uint32_t dofHalfW = 0;
    uint32_t dofHalfH = 0;

    BloomMipTarget bloomMips[kMaxBloomMips] = {};
    int bloomMipCount = 0;

    SDL_GPUTexture *upscaleSrcTex = nullptr;
    uint32_t upscaleSrcW = 0;
    uint32_t upscaleSrcH = 0;

    // Dynamic vertex staging ring for all HD-2D passes
    DynamicVertexRing dynamicRing;
    std::vector<uint8_t> stagedBytes;

    // Per-frame staged CPU data
    HD2DGpuSceneContext sceneCtx;
    bool hasSceneCtx = false;

    bool pass1bStaged = false;
    float pass1bCamFracX = 0.0f;
    float pass1bCamFracY = 0.0f;
    Pass1bProjUniforms pass1bProj = {};

    std::vector<HD2DWaterVertex> waterVerts;
    std::vector<HD2DWaterVertex> reflectVerts;
    WaterFragUniforms waterUniforms = {};
    uint32_t waterByteOffset = 0;
    uint32_t waterVertCount = 0;
    uint32_t reflectByteOffset = 0;
    uint32_t reflectVertCount = 0;

    std::vector<HD2DTelegraphVertex> telegraphVerts;
    TelegraphFragUniforms telegraphUniforms = {};
    uint32_t telegraphByteOffset = 0;
    uint32_t telegraphVertCount = 0;

    std::vector<HD2DShadowVertex> shadowDirVerts;
    std::vector<HD2DShadowVertex> shadowAoVerts;
    uint32_t shadowDirByteOffset = 0;
    uint32_t shadowDirVertCount = 0;
    uint32_t shadowAoByteOffset = 0;
    uint32_t shadowAoVertCount = 0;

    bool lightPassStaged = false;
    bool lightmapExecutedThisFrame = false;
    HD2DAmbientColor lightAmbient;
    std::vector<HD2DLightQuadVertex> lightVerts;
    uint32_t lightByteOffset = 0;
    uint32_t lightVertCount = 0;

    bool particlesStaged = false;
    std::vector<hd2d_particle_vertex_t> particleVerts;
    uint32_t particleByteOffset = 0;
    uint32_t particleAlphaCount = 0;
    uint32_t particleAddCount = 0;

    // Lightweight mirror of MOD-024 telegraph wire state for GPU Pass 1b
    HD2DTelegraphStore telegraphStore;
    bool telegraphProtocolRegistered = false;
    uint32_t telegraphHandlerId = 0;
    uint32_t telegraphWelcomeId = 0;
    uint32_t telegraphCapsId = 0;
    int telegraphLastMapIndex = -1;
    uint32_t lastKnownTicksMs = 0;

    // Phase 6 Tier B state & extension hooks (MOD-039..MOD-043)
    DioramaGBuffer dioramaGBuffer;
    MotionVectorPass motionPass;
    DioramaWorldPass dioramaWorldPass;
    ShadowMapPass shadowMapPass;
    FroxelVolumetricFog froxelFog;
    DioramaAoGiPass dioramaAoGi;
    DeferredPbrLighting deferredPbr;
    GpuParticleCompute gpuParticles;
    std::unique_ptr<IUpscaler> tierBHdrUpscaler;
    std::unique_ptr<IUpscaler> tierBPostFsrUpscaler;
    uint32_t lastCompositeSrcW = 0u;
    uint32_t lastCompositeSrcH = 0u;
    uint32_t lastCompositeDstW = 0u;
    uint32_t lastCompositeDstH = 0u;
    const char *lastCompositeUpscalerLabel = nullptr;
    int lastLoggedTierBUpscalerMode = -1;
    const char *lastLoggedTierBUpscalerLabel = nullptr;
    SDL_GPUTexture *tierBLitColorTex = nullptr;
    uint32_t tierBLitW = 0u;
    uint32_t tierBLitH = 0u;
    SDL_GPUTexture *tierBActiveCompositeTex = nullptr;
    bool tierBOutputReadyThisFrame = false;
    SDL_GPUShader *vsTierBBlit = nullptr;
    SDL_GPUShader *fsTierBBlit = nullptr;
    SDL_GPUGraphicsPipeline *pipTierBBlit = nullptr;
    std::vector<DioramaPointLight> tierBPointLights;
    uint32_t tierBLastTicksMs = 0u;
    int32_t tierBMaxDrawZ = 127;
    bool tierBNoDrawRoof = false;
    uint32_t tierBTeleportGen = 0u;
    float tierBCamFracX = 0.0f;
    float tierBCamFracY = 0.0f;
    float tierBWorldDepthRef = 0.0f;
    bool tierBLoggedIdle = false;
    bool tierBLoggedExec = false;
    bool tierBWorldPassLogged = false;
    bool tierBFullPipelineLogged = false;
    bool tierBDeferredCompositeActive = false;
    bool tierBPrePassesReady = false;
    bool tierBShadowsOk = false;
    bool tierBFroxelOk = false;
    bool tierBParticlesSimOk = false;
    uint32_t tierBFrameWidth = 0u;
    uint32_t tierBFrameHeight = 0u;
    DioramaOrthoCameraState tierBFrameCam;
    DioramaDeferredLightingParams tierBFramePbrCfg;

    HD2DTierBPreWorldHookFn tierBPreWorldHook = nullptr;
    void *tierBPreWorldUserData = nullptr;
    HD2DTierBWorldPassHookFn tierBWorldPassHook = nullptr;
    void *tierBWorldPassUserData = nullptr;
    HD2DTierBShadowPassHookFn tierBShadowPassHook = nullptr;
    void *tierBShadowPassUserData = nullptr;
    HD2DTierBFroxelFogHookFn tierBFroxelFogHook = nullptr;
    void *tierBFroxelFogUserData = nullptr;
    HD2DTierBParticleComputeHookFn tierBParticleComputeHook = nullptr;
    void *tierBParticleComputeUserData = nullptr;
    HD2DTierBUpscalerHookFn tierBUpscalerHook = nullptr;
    void *tierBUpscalerUserData = nullptr;
};

static HD2DGpuState s_hd2d;

static inline float ClampF(float v, float lo, float hi)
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

static inline uint32_t Align16(uint32_t v)
{
    return (v + 15u) & ~15u;
}

static uint32_t AppendStagedBytes(const void *data, uint32_t byteSize)
{
    if (data == nullptr || byteSize == 0u)
    {
        return 0u;
    }
    const uint32_t offset = Align16(uint32_t(s_hd2d.stagedBytes.size()));
    s_hd2d.stagedBytes.resize(size_t(offset) + size_t(byteSize));
    memcpy(s_hd2d.stagedBytes.data() + offset, data, byteSize);
    return offset;
}

static void HandleGpuTelegraphPacket(uint8_t, const uint8_t *payload, size_t payloadLen)
{
    HD2DTelegraphWireMsg msg;
    if (HD2DTelegraphs_DecodePayload(payload, payloadLen, &msg))
    {
        const uint32_t nowMs =
            (s_hd2d.lastKnownTicksMs != 0u) ? s_hd2d.lastKnownTicksMs : uint32_t(SDL_GetTicks());
        HD2DTelegraphs_ApplyMessage(&s_hd2d.telegraphStore, msg, nowMs);
    }
}

static void HandleGpuTelegraphWelcome(const ModernProtocol::WelcomeInfo &)
{
    HD2DTelegraphs_ClearStore(&s_hd2d.telegraphStore);
    s_hd2d.telegraphLastMapIndex = -1;
}

static void HandleGpuTelegraphCapsChanged(const ModernProtocol::CapsChangeInfo &)
{
    if (!ModernProtocol::HasCap(ModernProtocol::Cap_GroundTelegraph))
    {
        HD2DTelegraphs_ClearStore(&s_hd2d.telegraphStore);
    }
}

static void RegisterGpuTelegraphMirror()
{
    if (s_hd2d.telegraphProtocolRegistered)
    {
        return;
    }
    HD2DTelegraphs_InitStore(&s_hd2d.telegraphStore);
    s_hd2d.telegraphHandlerId = ModernProtocol::RegisterHandler(
        ModernProtocol::Op_GroundTelegraph, &HandleGpuTelegraphPacket);
    s_hd2d.telegraphWelcomeId = ModernProtocol::RegisterWelcomeHandler(&HandleGpuTelegraphWelcome);
    s_hd2d.telegraphCapsId =
        ModernProtocol::RegisterCapsChangedHandler(&HandleGpuTelegraphCapsChanged);
    s_hd2d.telegraphProtocolRegistered = true;
}

static void UnregisterGpuTelegraphMirror()
{
    if (!s_hd2d.telegraphProtocolRegistered)
    {
        return;
    }
    if (s_hd2d.telegraphHandlerId != 0u)
    {
        ModernProtocol::UnregisterHandler(
            ModernProtocol::Op_GroundTelegraph, s_hd2d.telegraphHandlerId);
        s_hd2d.telegraphHandlerId = 0u;
    }
    if (s_hd2d.telegraphWelcomeId != 0u)
    {
        ModernProtocol::UnregisterWelcomeHandler(s_hd2d.telegraphWelcomeId);
        s_hd2d.telegraphWelcomeId = 0u;
    }
    if (s_hd2d.telegraphCapsId != 0u)
    {
        ModernProtocol::UnregisterCapsChangedHandler(s_hd2d.telegraphCapsId);
        s_hd2d.telegraphCapsId = 0u;
    }
    HD2DTelegraphs_ClearStore(&s_hd2d.telegraphStore);
    s_hd2d.telegraphLastMapIndex = -1;
    s_hd2d.telegraphProtocolRegistered = false;
}

static SDL_GPUShader *CreateMetallibShader(
    SDL_GPUDevice *device,
    const uint8_t *libBytes,
    size_t libSize,
    const char *entrypoint,
    SDL_GPUShaderStage stage,
    uint32_t numSamplers,
    uint32_t numUniformBuffers)
{
    if (device == nullptr || libBytes == nullptr || libSize == 0u || entrypoint == nullptr)
    {
        return nullptr;
    }
    SDL_GPUShaderCreateInfo info = {};
    info.code = libBytes;
    info.code_size = libSize;
    info.entrypoint = entrypoint;
    info.format = SDL_GPU_SHADERFORMAT_METALLIB;
    info.stage = stage;
    info.num_samplers = numSamplers;
    info.num_storage_textures = 0;
    info.num_storage_buffers = 0;
    info.num_uniform_buffers = numUniformBuffers;

    SDL_GPUShader *shader = SDL_CreateGPUShader(device, &info);
    if (shader == nullptr)
    {
        Error(
            Renderer,
            "HD2DGpuPipelines: SDL_CreateGPUShader(%s) failed: %s",
            entrypoint,
            SDL_GetError());
    }
    return shader;
}

static SDL_GPUTexture *CreateRenderTarget2D(
    SDL_GPUDevice *device, uint32_t w, uint32_t h, SDL_GPUTextureFormat fmt)
{
    if (device == nullptr || w == 0u || h == 0u)
    {
        return nullptr;
    }
    SDL_GPUTextureCreateInfo info = {};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = fmt;
    info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    info.width = w;
    info.height = h;
    info.layer_count_or_depth = 1;
    info.num_levels = 1;
    info.sample_count = SDL_GPU_SAMPLECOUNT_1;

    SDL_GPUTexture *tex = SDL_CreateGPUTexture(device, &info);
    if (tex == nullptr)
    {
        Error(
            Renderer,
            "HD2DGpuPipelines: SDL_CreateGPUTexture(%ux%u fmt=%d) failed: %s",
            w,
            h,
            int(fmt),
            SDL_GetError());
    }
    return tex;
}

static void ReleaseOffscreenTargets(SDL_GPUDevice *device)
{
    auto releaseTex = [device](SDL_GPUTexture *&t) {
        if (device != nullptr && t != nullptr)
        {
            SDL_ReleaseGPUTexture(device, t);
        }
        t = nullptr;
    };

    releaseTex(s_hd2d.lightmapTex);
    s_hd2d.lightmapW = 0;
    s_hd2d.lightmapH = 0;

    releaseTex(s_hd2d.dofLitTex);
    releaseTex(s_hd2d.dofOutTex);
    releaseTex(s_hd2d.dofBlurA);
    releaseTex(s_hd2d.dofBlurB);
    s_hd2d.dofHalfW = 0;
    s_hd2d.dofHalfH = 0;

    for (int i = 0; i < kMaxBloomMips; ++i)
    {
        releaseTex(s_hd2d.bloomMips[i].texture);
        s_hd2d.bloomMips[i].width = 0;
        s_hd2d.bloomMips[i].height = 0;
    }
    s_hd2d.bloomMipCount = 0;

    releaseTex(s_hd2d.upscaleSrcTex);
    s_hd2d.upscaleSrcW = 0;
    s_hd2d.upscaleSrcH = 0;

    s_hd2d.targetSceneW = 0;
    s_hd2d.targetSceneH = 0;
}

static void ReleaseSwapchainPipelines(SDL_GPUDevice *device)
{
    auto releasePip = [device](SDL_GPUGraphicsPipeline *&p) {
        if (device != nullptr && p != nullptr)
        {
            SDL_ReleaseGPUGraphicsPipeline(device, p);
        }
        p = nullptr;
    };
    releasePip(s_hd2d.pipTonemapToSwapchain);
    releasePip(s_hd2d.pipUpscaleNearest);
    releasePip(s_hd2d.pipUpscaleSharpBilinear);
    releasePip(s_hd2d.pipUpscaleMmpx);
    s_hd2d.cachedSwapchainFormat = SDL_GPU_TEXTUREFORMAT_INVALID;
}

static SDL_GPUGraphicsPipeline *CreateFullscreenPipeline(
    SDL_GPUDevice *device,
    SDL_GPUShader *fs,
    SDL_GPUTextureFormat colorFmt,
    bool hasDepthStencil,
    bool additiveBlend)
{
    if (device == nullptr || s_hd2d.vsFullscreen == nullptr || fs == nullptr)
    {
        return nullptr;
    }

    SDL_GPUColorTargetDescription colorDesc = {};
    colorDesc.format = colorFmt;
    colorDesc.blend_state.enable_blend = additiveBlend;
    if (additiveBlend)
    {
        colorDesc.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        colorDesc.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        colorDesc.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
        colorDesc.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        colorDesc.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        colorDesc.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    }

    SDL_GPUGraphicsPipelineCreateInfo info = {};
    info.vertex_shader = s_hd2d.vsFullscreen;
    info.fragment_shader = fs;
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    info.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    info.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;

    info.target_info.color_target_descriptions = &colorDesc;
    info.target_info.num_color_targets = 1;
    info.target_info.has_depth_stencil_target = hasDepthStencil;
    info.target_info.depth_stencil_format =
        hasDepthStencil ? RenderGPUDevice_GetDepthStencilFormat() : SDL_GPU_TEXTUREFORMAT_INVALID;

    SDL_GPUGraphicsPipeline *pip = SDL_CreateGPUGraphicsPipeline(device, &info);
    if (pip == nullptr)
    {
        Error(Renderer, "HD2DGpuPipelines: fullscreen pipeline creation failed: %s", SDL_GetError());
    }
    return pip;
}

static bool EnsureSwapchainPipelines(SDL_GPUDevice *device)
{
    const SDL_GPUTextureFormat swapFmt = RenderGPUDevice_GetSwapchainFormat();
    if (s_hd2d.cachedSwapchainFormat == swapFmt && s_hd2d.pipTonemapToSwapchain != nullptr &&
        s_hd2d.pipUpscaleNearest != nullptr && s_hd2d.pipUpscaleSharpBilinear != nullptr &&
        s_hd2d.pipUpscaleMmpx != nullptr)
    {
        return true;
    }

    ReleaseSwapchainPipelines(device);

    const bool hasSwapDS = (RenderGPUDevice_GetDepthStencilFormat() != SDL_GPU_TEXTUREFORMAT_INVALID);
    s_hd2d.pipTonemapToSwapchain =
        CreateFullscreenPipeline(device, s_hd2d.fsTonemapComposite, swapFmt, hasSwapDS, false);
    s_hd2d.pipUpscaleNearest =
        CreateFullscreenPipeline(device, s_hd2d.fsUpscaleNearest, swapFmt, hasSwapDS, false);
    s_hd2d.pipUpscaleSharpBilinear =
        CreateFullscreenPipeline(device, s_hd2d.fsUpscaleSharpBilinear, swapFmt, hasSwapDS, false);
    s_hd2d.pipUpscaleMmpx =
        CreateFullscreenPipeline(device, s_hd2d.fsUpscaleMmpx, swapFmt, hasSwapDS, false);

    if (s_hd2d.pipTonemapToSwapchain == nullptr || s_hd2d.pipUpscaleNearest == nullptr ||
        s_hd2d.pipUpscaleSharpBilinear == nullptr || s_hd2d.pipUpscaleMmpx == nullptr)
    {
        ReleaseSwapchainPipelines(device);
        return false;
    }
    s_hd2d.cachedSwapchainFormat = swapFmt;
    return true;
}

static bool CreateStaticPipelines(SDL_GPUDevice *device)
{
    const SDL_GPUTextureFormat hdrFmt = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    const SDL_GPUTextureFormat ldrFmt = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    const SDL_GPUTextureFormat dsFmt = RenderGPUDevice_GetDepthStencilFormat();

    // 1. Lightmap additive point light pipeline (RGBA16F, no depth-stencil, blend ONE/ONE)
    {
        SDL_GPUVertexBufferDescription vb = {};
        vb.slot = 0;
        vb.pitch = sizeof(HD2DLightQuadVertex);
        vb.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;

        SDL_GPUVertexAttribute attrs[3] = {};
        attrs[0].location = 0;
        attrs[0].buffer_slot = 0;
        attrs[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
        attrs[0].offset = uint32_t(offsetof(HD2DLightQuadVertex, ndcPos));
        attrs[1].location = 1;
        attrs[1].buffer_slot = 0;
        attrs[1].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
        attrs[1].offset = uint32_t(offsetof(HD2DLightQuadVertex, localUV));
        attrs[2].location = 2;
        attrs[2].buffer_slot = 0;
        attrs[2].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
        attrs[2].offset = uint32_t(offsetof(HD2DLightQuadVertex, radiance));

        SDL_GPUColorTargetDescription ct = {};
        ct.format = hdrFmt;
        ct.blend_state.enable_blend = true;
        ct.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
        ct.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;

        SDL_GPUGraphicsPipelineCreateInfo info = {};
        info.vertex_shader = s_hd2d.vsLight;
        info.fragment_shader = s_hd2d.fsLight;
        info.vertex_input_state.vertex_buffer_descriptions = &vb;
        info.vertex_input_state.num_vertex_buffers = 1;
        info.vertex_input_state.vertex_attributes = attrs;
        info.vertex_input_state.num_vertex_attributes = 3;
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
        info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
        info.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.target_info.color_target_descriptions = &ct;
        info.target_info.num_color_targets = 1;
        info.target_info.has_depth_stencil_target = false;
        info.target_info.depth_stencil_format = SDL_GPU_TEXTUREFORMAT_INVALID;
        s_hd2d.pipLight = SDL_CreateGPUGraphicsPipeline(device, &info);
        if (s_hd2d.pipLight == nullptr)
        {
            return false;
        }
    }

    // 2. Water shimmer (writes stencil=1) & Water reflections (tests stencil==1)
    {
        SDL_GPUVertexBufferDescription vb = {};
        vb.slot = 0;
        vb.pitch = sizeof(HD2DWaterVertex);
        vb.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;

        SDL_GPUVertexAttribute attrs[5] = {};
        attrs[0].location = 0;
        attrs[0].buffer_slot = 0;
        attrs[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3;
        attrs[0].offset = uint32_t(offsetof(HD2DWaterVertex, pos));
        attrs[1].location = 1;
        attrs[1].buffer_slot = 0;
        attrs[1].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
        attrs[1].offset = uint32_t(offsetof(HD2DWaterVertex, worldPos));
        attrs[2].location = 2;
        attrs[2].buffer_slot = 0;
        attrs[2].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
        attrs[2].offset = uint32_t(offsetof(HD2DWaterVertex, localUV));
        attrs[3].location = 3;
        attrs[3].buffer_slot = 0;
        attrs[3].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
        attrs[3].offset = uint32_t(offsetof(HD2DWaterVertex, shoreEdges));
        attrs[4].location = 4;
        attrs[4].buffer_slot = 0;
        attrs[4].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
        attrs[4].offset = uint32_t(offsetof(HD2DWaterVertex, params));

        SDL_GPUColorTargetDescription ct = {};
        ct.format = hdrFmt;
        ct.blend_state.enable_blend = true;
        ct.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        ct.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
        ct.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        ct.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;

        SDL_GPUGraphicsPipelineCreateInfo info = {};
        info.vertex_shader = s_hd2d.vsWater;
        info.fragment_shader = s_hd2d.fsWater;
        info.vertex_input_state.vertex_buffer_descriptions = &vb;
        info.vertex_input_state.num_vertex_buffers = 1;
        info.vertex_input_state.vertex_attributes = attrs;
        info.vertex_input_state.num_vertex_attributes = 5;
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
        info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
        info.rasterizer_state.enable_depth_clip = true;
        info.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.depth_stencil_state.enable_depth_test = true;
        info.depth_stencil_state.enable_depth_write = false;
        info.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
        info.depth_stencil_state.enable_stencil_test = true;
        info.depth_stencil_state.compare_mask = 0xFFu;
        info.depth_stencil_state.write_mask = 0xFFu;

        SDL_GPUStencilOpState waterSt = {};
        waterSt.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
        waterSt.fail_op = SDL_GPU_STENCILOP_KEEP;
        waterSt.depth_fail_op = SDL_GPU_STENCILOP_KEEP;
        waterSt.pass_op = SDL_GPU_STENCILOP_REPLACE;
        info.depth_stencil_state.front_stencil_state = waterSt;
        info.depth_stencil_state.back_stencil_state = waterSt;

        info.target_info.color_target_descriptions = &ct;
        info.target_info.num_color_targets = 1;
        info.target_info.has_depth_stencil_target = true;
        info.target_info.depth_stencil_format = dsFmt;
        s_hd2d.pipWater = SDL_CreateGPUGraphicsPipeline(device, &info);
        if (s_hd2d.pipWater == nullptr)
        {
            return false;
        }

        // Reflections test stencil == 1, keep stencil, depth test LEQUAL, depth write OFF
        SDL_GPUStencilOpState reflSt = {};
        reflSt.compare_op = SDL_GPU_COMPAREOP_EQUAL;
        reflSt.fail_op = SDL_GPU_STENCILOP_KEEP;
        reflSt.depth_fail_op = SDL_GPU_STENCILOP_KEEP;
        reflSt.pass_op = SDL_GPU_STENCILOP_KEEP;
        info.depth_stencil_state.write_mask = 0x00u;
        info.depth_stencil_state.front_stencil_state = reflSt;
        info.depth_stencil_state.back_stencil_state = reflSt;
        s_hd2d.pipWaterReflect = SDL_CreateGPUGraphicsPipeline(device, &info);
        if (s_hd2d.pipWaterReflect == nullptr)
        {
            return false;
        }
    }

    // 3. MOD-024 Pass 1b Ground Telegraphs (depth LEQUAL, depth write OFF, premul RGB, preserve alpha)
    {
        SDL_GPUVertexBufferDescription vb = {};
        vb.slot = 0;
        vb.pitch = sizeof(HD2DTelegraphVertex);
        vb.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;

        SDL_GPUVertexAttribute attrs[5] = {};
        attrs[0].location = 0;
        attrs[0].buffer_slot = 0;
        attrs[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3;
        attrs[0].offset = uint32_t(offsetof(HD2DTelegraphVertex, pos));
        attrs[1].location = 1;
        attrs[1].buffer_slot = 0;
        attrs[1].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
        attrs[1].offset = uint32_t(offsetof(HD2DTelegraphVertex, worldPos));
        attrs[2].location = 2;
        attrs[2].buffer_slot = 0;
        attrs[2].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
        attrs[2].offset = uint32_t(offsetof(HD2DTelegraphVertex, centerRad));
        attrs[3].location = 3;
        attrs[3].buffer_slot = 0;
        attrs[3].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
        attrs[3].offset = uint32_t(offsetof(HD2DTelegraphVertex, angleArc));
        attrs[4].location = 4;
        attrs[4].buffer_slot = 0;
        attrs[4].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
        attrs[4].offset = uint32_t(offsetof(HD2DTelegraphVertex, state));

        SDL_GPUColorTargetDescription ct = {};
        ct.format = hdrFmt;
        ct.blend_state.enable_blend = true;
        ct.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        ct.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
        ct.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        ct.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;

        SDL_GPUGraphicsPipelineCreateInfo info = {};
        info.vertex_shader = s_hd2d.vsTelegraph;
        info.fragment_shader = s_hd2d.fsTelegraph;
        info.vertex_input_state.vertex_buffer_descriptions = &vb;
        info.vertex_input_state.num_vertex_buffers = 1;
        info.vertex_input_state.vertex_attributes = attrs;
        info.vertex_input_state.num_vertex_attributes = 5;
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
        info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
        info.rasterizer_state.enable_depth_clip = true;
        info.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.depth_stencil_state.enable_depth_test = true;
        info.depth_stencil_state.enable_depth_write = false;
        info.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
        info.target_info.color_target_descriptions = &ct;
        info.target_info.num_color_targets = 1;
        info.target_info.has_depth_stencil_target = true;
        info.target_info.depth_stencil_format = dsFmt;
        s_hd2d.pipTelegraph = SDL_CreateGPUGraphicsPipeline(device, &info);
        if (s_hd2d.pipTelegraph == nullptr)
        {
            return false;
        }
    }

    // 4. MOD-010 Pass 1b Stencil-Once Directional Shadows & Contact AO
    {
        SDL_GPUVertexBufferDescription vb = {};
        vb.slot = 0;
        vb.pitch = sizeof(HD2DShadowVertex);
        vb.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;

        SDL_GPUVertexAttribute attrs[3] = {};
        attrs[0].location = 0;
        attrs[0].buffer_slot = 0;
        attrs[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3;
        attrs[0].offset = uint32_t(offsetof(HD2DShadowVertex, pos));
        attrs[1].location = 1;
        attrs[1].buffer_slot = 0;
        attrs[1].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
        attrs[1].offset = uint32_t(offsetof(HD2DShadowVertex, localUV));
        attrs[2].location = 2;
        attrs[2].buffer_slot = 0;
        attrs[2].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
        attrs[2].offset = uint32_t(offsetof(HD2DShadowVertex, params));

        SDL_GPUColorTargetDescription ct = {};
        ct.format = hdrFmt;
        ct.blend_state.enable_blend = true;
        ct.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        ct.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        ct.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
        ct.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        ct.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        ct.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;

        SDL_GPUGraphicsPipelineCreateInfo info = {};
        info.vertex_shader = s_hd2d.vsShadow;
        info.fragment_shader = s_hd2d.fsShadow;
        info.vertex_input_state.vertex_buffer_descriptions = &vb;
        info.vertex_input_state.num_vertex_buffers = 1;
        info.vertex_input_state.vertex_attributes = attrs;
        info.vertex_input_state.num_vertex_attributes = 3;
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
        info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
        info.rasterizer_state.enable_depth_clip = true;
        info.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.depth_stencil_state.enable_depth_test = true;
        info.depth_stencil_state.enable_depth_write = false;
        info.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
        info.depth_stencil_state.enable_stencil_test = true;
        info.depth_stencil_state.compare_mask = 0xFFu;
        info.depth_stencil_state.write_mask = 0xFFu;

        SDL_GPUStencilOpState shSt = {};
        shSt.compare_op = SDL_GPU_COMPAREOP_EQUAL;
        shSt.fail_op = SDL_GPU_STENCILOP_KEEP;
        shSt.depth_fail_op = SDL_GPU_STENCILOP_KEEP;
        shSt.pass_op = SDL_GPU_STENCILOP_INCREMENT_AND_CLAMP;
        info.depth_stencil_state.front_stencil_state = shSt;
        info.depth_stencil_state.back_stencil_state = shSt;

        info.target_info.color_target_descriptions = &ct;
        info.target_info.num_color_targets = 1;
        info.target_info.has_depth_stencil_target = true;
        info.target_info.depth_stencil_format = dsFmt;
        s_hd2d.pipShadowDir = SDL_CreateGPUGraphicsPipeline(device, &info);
        if (s_hd2d.pipShadowDir == nullptr)
        {
            return false;
        }

        info.depth_stencil_state.enable_stencil_test = false;
        s_hd2d.pipShadowAo = SDL_CreateGPUGraphicsPipeline(device, &info);
        if (s_hd2d.pipShadowAo == nullptr)
        {
            return false;
        }
    }

    // 5. MOD-013 GPU Weather & Spell Particles (Alpha + Additive HDR into Scene FBO)
    {
        SDL_GPUVertexBufferDescription vb = {};
        vb.slot = 0;
        vb.pitch = sizeof(hd2d_particle_vertex_t);
        vb.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;

        SDL_GPUVertexAttribute attrs[4] = {};
        attrs[0].location = 0;
        attrs[0].buffer_slot = 0;
        attrs[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
        attrs[0].offset = uint32_t(offsetof(hd2d_particle_vertex_t, ndc_pos));
        attrs[1].location = 1;
        attrs[1].buffer_slot = 0;
        attrs[1].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
        attrs[1].offset = uint32_t(offsetof(hd2d_particle_vertex_t, local_uv));
        attrs[2].location = 2;
        attrs[2].buffer_slot = 0;
        attrs[2].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
        attrs[2].offset = uint32_t(offsetof(hd2d_particle_vertex_t, color));
        attrs[3].location = 3;
        attrs[3].buffer_slot = 0;
        attrs[3].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
        attrs[3].offset = uint32_t(offsetof(hd2d_particle_vertex_t, meta));

        SDL_GPUColorTargetDescription ct = {};
        ct.format = hdrFmt;
        ct.blend_state.enable_blend = true;
        ct.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        ct.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        ct.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
        ct.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        ct.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        ct.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;

        SDL_GPUGraphicsPipelineCreateInfo info = {};
        info.vertex_shader = s_hd2d.vsParticle;
        info.fragment_shader = s_hd2d.fsParticle;
        info.vertex_input_state.vertex_buffer_descriptions = &vb;
        info.vertex_input_state.num_vertex_buffers = 1;
        info.vertex_input_state.vertex_attributes = attrs;
        info.vertex_input_state.num_vertex_attributes = 4;
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
        info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
        info.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.target_info.color_target_descriptions = &ct;
        info.target_info.num_color_targets = 1;
        info.target_info.has_depth_stencil_target = true;
        info.target_info.depth_stencil_format = dsFmt;

        s_hd2d.pipParticleAlpha = SDL_CreateGPUGraphicsPipeline(device, &info);
        if (s_hd2d.pipParticleAlpha == nullptr)
        {
            return false;
        }

        ct.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        s_hd2d.pipParticleAdd = SDL_CreateGPUGraphicsPipeline(device, &info);
        if (s_hd2d.pipParticleAdd == nullptr)
        {
            return false;
        }
    }

    // 6. Fullscreen HDR post pipelines (RGBA16F, no depth-stencil)
    s_hd2d.pipDofLitHaze = CreateFullscreenPipeline(device, s_hd2d.fsDofLitHaze, hdrFmt, false, false);
    s_hd2d.pipDofBlur = CreateFullscreenPipeline(device, s_hd2d.fsDofBlur, hdrFmt, false, false);
    s_hd2d.pipDofCombine = CreateFullscreenPipeline(device, s_hd2d.fsDofCombine, hdrFmt, false, false);
    s_hd2d.pipBloomPrefilter =
        CreateFullscreenPipeline(device, s_hd2d.fsBloomPrefilter, hdrFmt, false, false);
    s_hd2d.pipBloomDownsample =
        CreateFullscreenPipeline(device, s_hd2d.fsBloomDownsample, hdrFmt, false, false);
    s_hd2d.pipBloomUpsample =
        CreateFullscreenPipeline(device, s_hd2d.fsBloomUpsample, hdrFmt, false, true);
    s_hd2d.pipTonemapToLdr =
        CreateFullscreenPipeline(device, s_hd2d.fsTonemapComposite, ldrFmt, false, false);

    if (s_hd2d.pipDofLitHaze == nullptr || s_hd2d.pipDofBlur == nullptr ||
        s_hd2d.pipDofCombine == nullptr || s_hd2d.pipBloomPrefilter == nullptr ||
        s_hd2d.pipBloomDownsample == nullptr || s_hd2d.pipBloomUpsample == nullptr ||
        s_hd2d.pipTonemapToLdr == nullptr)
    {
        return false;
    }

    return EnsureSwapchainPipelines(device);
}

static void ComputePass1bOrthoZO(
    int viewportX,
    int viewportY,
    int viewportWidth,
    int viewportHeight,
    float sceneScale,
    int nearZ,
    int farZ,
    float camFracX,
    float camFracY,
    float outMat4[16])
{
    const float scale = (sceneScale != 0.0f) ? sceneScale : 1.0f;
    const float right = float(viewportX + viewportWidth);
    const float neededH = float(viewportY + viewportHeight);
    const float scaledRight = right * scale;
    const float scaledLeft = float(viewportX) * scale - (scaledRight - right);
    const float scaledBottom = neededH * scale;
    const float scaledTop = float(viewportY) * scale - (scaledBottom - neededH);

    glm::mat4 proj = glm::orthoZO(
        scaledLeft, scaledRight, scaledBottom, scaledTop, float(nearZ), float(farZ));
    if (camFracX != 0.0f || camFracY != 0.0f)
    {
        proj = glm::translate(proj, glm::vec3(camFracX, camFracY, 0.0f));
    }
    memcpy(outMat4, glm::value_ptr(proj), sizeof(float) * 16u);
}

static void RunFullscreenPass(
    SDL_GPUCommandBuffer *cmdBuf,
    SDL_GPUTexture *dstTex,
    SDL_GPUTexture *dstDS,
    bool clearDst,
    bool loadDst,
    uint32_t vpX,
    uint32_t vpY,
    uint32_t vpW,
    uint32_t vpH,
    SDL_GPUGraphicsPipeline *pipeline,
    const SDL_GPUTextureSamplerBinding *samplers,
    uint32_t samplerCount,
    const void *fragUniforms,
    uint32_t fragUniformSize)
{
    if (cmdBuf == nullptr || dstTex == nullptr || pipeline == nullptr || vpW == 0u || vpH == 0u)
    {
        return;
    }

    SDL_GPUColorTargetInfo colorTarget = {};
    colorTarget.texture = dstTex;
    colorTarget.load_op =
        clearDst ? SDL_GPU_LOADOP_CLEAR : (loadDst ? SDL_GPU_LOADOP_LOAD : SDL_GPU_LOADOP_DONT_CARE);
    colorTarget.store_op = SDL_GPU_STOREOP_STORE;
    colorTarget.clear_color = { 0.0f, 0.0f, 0.0f, 1.0f };
    colorTarget.cycle = false;

    SDL_GPUDepthStencilTargetInfo dsTarget = {};
    const SDL_GPUDepthStencilTargetInfo *dsPtr = nullptr;
    if (dstDS != nullptr)
    {
        dsTarget.texture = dstDS;
        dsTarget.clear_depth = 1.0f;
        dsTarget.clear_stencil = 0;
        dsTarget.load_op = clearDst ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        dsTarget.store_op = SDL_GPU_STOREOP_STORE;
        dsTarget.stencil_load_op = clearDst ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        dsTarget.stencil_store_op = SDL_GPU_STOREOP_STORE;
        dsTarget.cycle = false;
        dsPtr = &dsTarget;
    }

    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmdBuf, &colorTarget, 1, dsPtr);
    if (pass == nullptr)
    {
        return;
    }

    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    SDL_GPUViewport vp = { float(vpX), float(vpY), float(vpW), float(vpH), 0.0f, 1.0f };
    SDL_SetGPUViewport(pass, &vp);
    SDL_Rect sc = { int(vpX), int(vpY), int(vpW), int(vpH) };
    SDL_SetGPUScissor(pass, &sc);

    if (samplers != nullptr && samplerCount > 0u)
    {
        SDL_BindGPUFragmentSamplers(pass, 0, samplers, samplerCount);
    }
    if (fragUniforms != nullptr && fragUniformSize > 0u)
    {
        SDL_PushGPUFragmentUniformData(cmdBuf, 0, fragUniforms, fragUniformSize);
    }

    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
}

static void PushWorldMaterialUniforms(SDL_GPUCommandBuffer *cmdBuf)
{
    if (cmdBuf == nullptr)
    {
        return;
    }
    WorldMaterialUniforms matU = {};
    matU.uDomLightDir[0] = 0.0f;
    matU.uDomLightDir[1] = 0.0f;
    matU.uDomLightDir[2] = 1.0f;
    matU.uDomLightDir[3] = 0.0f;
    matU.uDomLightColor[0] = 1.0f;
    matU.uDomLightColor[1] = 0.96f;
    matU.uDomLightColor[2] = 0.90f;
    matU.uDomLightColor[3] = 0.65f;

    const bool hd2dActive = HD2DPassHost_IsActive();
    if (hd2dActive)
    {
        HD2DLighting_GetDominantLightUniforms(matU.uDomLightDir, matU.uDomLightColor);
    }

    // Use DXT5nm normal decoding whenever any DXT5nm-encoded normal array was uploaded
    // (including BC3_DXT5nm on Metal or GL 4.1); ASTC/RGBA8 RGB arrays report false.
    const bool useDxt5nm = CRenderTexture::HasAnyDxt5nmArray();
    const bool tierBActive =
        hd2dActive && s_hd2d.tierBPrePassesReady &&
        (HD2DGpuPipelines_GetActiveRendererTier() == kDioramaRendererTierB_Diorama);
    matU.uMaterialFlags[0] = useDxt5nm ? 1.0f : 0.0f;
    matU.uMaterialFlags[1] = 2.25f; // Selective HDR emissive radiance scale (> 1.12 Tier B / 1.22 Karis threshold)
    matU.uMaterialFlags[2] = hd2dActive ? 1.0f : 0.0f; // Gate _n/_e shading strictly to HD-2D active frames
    matU.uMaterialFlags[3] = tierBActive ? 1.0f : 0.0f;

    SDL_PushGPUFragmentUniformData(cmdBuf, 1, &matU, sizeof(matU));
}

static bool HasAnyAllocatedTierBResources()
{
    return s_hd2d.dioramaGBuffer.IsAllocated() ||
           s_hd2d.dioramaWorldPass.GetTotalCacheBytes() > 0ull ||
           s_hd2d.shadowMapPass.IsAllocated() || s_hd2d.froxelFog.IsAllocated() ||
           s_hd2d.dioramaAoGi.IsAllocated() ||
           s_hd2d.gpuParticles.IsAllocated() || s_hd2d.tierBLitColorTex != nullptr ||
           (s_hd2d.tierBHdrUpscaler && s_hd2d.tierBHdrUpscaler->GetAllocatedBytes() > 0ull) ||
           (s_hd2d.tierBPostFsrUpscaler && s_hd2d.tierBPostFsrUpscaler->GetAllocatedBytes() > 0ull);
}

static void OnHD2DWorldPreRender(SDL_GPUCommandBuffer *cmdBuf, void *)
{
    if (cmdBuf == nullptr)
    {
        return;
    }

    // Phase 6 Tier B lazy G-Buffer + DioramaWorldPass + MotionVectorPass sync (MOD-039..MOD-043).
    // Strictly 0 MB allocated when RendererTier != 2 (Classic 0 or Tier A 1).
    const int activeTier = HD2DGpuPipelines_GetActiveRendererTier();
    if (activeTier != kDioramaRendererTierB_Diorama)
    {
        if (HasAnyAllocatedTierBResources() || s_hd2d.dioramaWorldPass.IsReady())
        {
            HD2DGpuPipelines_ReleaseTierBResources();
        }
        if (!s_hd2d.tierBLoggedIdle)
        {
            s_hd2d.tierBLoggedIdle = true;
            s_hd2d.tierBLoggedExec = false;
            s_hd2d.tierBWorldPassLogged = false;
            s_hd2d.tierBFullPipelineLogged = false;
            Info(
                Renderer,
                "MOD-043 Tier B inactive: rendererTier=%d totalTierBBytes=0 (0.00 MB)",
                activeTier);
        }
        PushWorldMaterialUniforms(cmdBuf);
        return;
    }

    s_hd2d.tierBLoggedIdle = false;

    // Major #2 fix: do NOT allocate G-Buffer or dispatch empty Tier B passes on login/menu
    // screens or when VisualPreset == 0 (!hasSceneCtx or !HD2DPassHost_IsActive()).
    if (!s_hd2d.hasSceneCtx || !HD2DPassHost_IsActive() ||
        s_hd2d.sceneCtx.frameDesc.viewportWidth <= 0 ||
        s_hd2d.sceneCtx.frameDesc.viewportHeight <= 0)
    {
        if (HasAnyAllocatedTierBResources())
        {
            HD2DGpuPipelines_ReleaseTierBResources();
        }
        PushWorldMaterialUniforms(cmdBuf);
        return;
    }

    const uint32_t activeW =
        (s_hd2d.targetSceneW > 0u) ? s_hd2d.targetSceneW : uint32_t(s_hd2d.sceneCtx.frameDesc.viewportWidth);
    const uint32_t activeH =
        (s_hd2d.targetSceneH > 0u) ? s_hd2d.targetSceneH : uint32_t(s_hd2d.sceneCtx.frameDesc.viewportHeight);
    if (activeW > 0u && activeH > 0u)
    {
        DioramaOrthoCameraState cam;
        cam.rendererTier = activeTier;
        cam.maxDrawZ = s_hd2d.tierBMaxDrawZ;
        cam.noDrawRoof = s_hd2d.tierBNoDrawRoof;
        cam.teleportGeneration = s_hd2d.tierBTeleportGen;

        const HD2DGpuSceneContext &sc = s_hd2d.sceneCtx;
        const HD2DFrameDesc &desc = sc.frameDesc;
        cam.viewportX = desc.viewportX;
        cam.viewportY = desc.viewportY;
        cam.viewportWidth = desc.viewportWidth;
        cam.viewportHeight = desc.viewportHeight;
        cam.sceneScale = (desc.sceneScale != 0.0f) ? desc.sceneScale : 1.0f;
        cam.nearZ = desc.cameraNearZ;
        cam.farZ = desc.cameraFarZ;
        // Exact continuous orthographic world-pixel origin matching GameScreen DrawX/DrawY:
        // worldPosPx - worldOriginPx == RealDraw - WindowDrawOffset + camFrac.
        cam.worldOriginPxX = float(sc.windowDrawOffsetX) - s_hd2d.tierBCamFracX;
        cam.worldOriginPxY = float(sc.windowDrawOffsetY) - s_hd2d.tierBCamFracY;
        cam.mapIndex = sc.mapIndex;

        HD2DGpuPipelines_ExecuteTierBPasses(cmdBuf, activeW, activeH, cam, nullptr, nullptr);
    }

    // MOD-039 Minor #2 fix: push WorldMaterialUniforms to fragment slot 1 strictly AFTER
    // Tier B passes so no Tier B shader can clobber slot 1 before 2D/HD sprites draw.
    PushWorldMaterialUniforms(cmdBuf);
}

static bool EnsureTierBLitTargetAndBlitPipeline(
    SDL_GPUDevice *device, uint32_t width, uint32_t height)
{
    if (device == nullptr || width == 0u || height == 0u)
    {
        return false;
    }

    if (s_hd2d.tierBLitColorTex == nullptr || s_hd2d.tierBLitW != width ||
        s_hd2d.tierBLitH != height)
    {
        if (s_hd2d.tierBLitColorTex != nullptr)
        {
            SDL_ReleaseGPUTexture(device, s_hd2d.tierBLitColorTex);
            s_hd2d.tierBLitColorTex = nullptr;
            s_hd2d.tierBLitW = 0u;
            s_hd2d.tierBLitH = 0u;
        }
        s_hd2d.tierBLitColorTex = CreateRenderTarget2D(
            device, width, height, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
        if (s_hd2d.tierBLitColorTex == nullptr)
        {
            return false;
        }
        s_hd2d.tierBLitW = width;
        s_hd2d.tierBLitH = height;
    }

#if defined(XUO_DIORAMA_HAS_FSR1_METALLIB)
    if (s_hd2d.pipTierBBlit == nullptr)
    {
        if (s_hd2d.vsTierBBlit == nullptr)
        {
            s_hd2d.vsTierBBlit = CreateMetallibShader(
                device,
                kFsr1RcasMetallib,
                kFsr1RcasMetallib_size,
                "vs_tierb_bg_blit",
                SDL_GPU_SHADERSTAGE_VERTEX,
                0u,
                0u);
        }
        if (s_hd2d.fsTierBBlit == nullptr)
        {
            s_hd2d.fsTierBBlit = CreateMetallibShader(
                device,
                kFsr1RcasMetallib,
                kFsr1RcasMetallib_size,
                "fs_tierb_bg_blit",
                SDL_GPU_SHADERSTAGE_FRAGMENT,
                2u,
                1u);
        }
        if (s_hd2d.vsTierBBlit != nullptr && s_hd2d.fsTierBBlit != nullptr)
        {
            SDL_GPUColorTargetDescription ct = {};
            ct.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
            ct.blend_state.enable_blend = false;

            SDL_GPUGraphicsPipelineCreateInfo pipInfo = {};
            pipInfo.vertex_shader = s_hd2d.vsTierBBlit;
            pipInfo.fragment_shader = s_hd2d.fsTierBBlit;
            pipInfo.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
            pipInfo.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
            pipInfo.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
            pipInfo.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
            pipInfo.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
            pipInfo.depth_stencil_state.enable_depth_test = true;
            pipInfo.depth_stencil_state.enable_depth_write = false;
            pipInfo.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
            pipInfo.depth_stencil_state.enable_stencil_test = false;
            pipInfo.target_info.color_target_descriptions = &ct;
            pipInfo.target_info.num_color_targets = 1u;
            pipInfo.target_info.has_depth_stencil_target = true;
            pipInfo.target_info.depth_stencil_format = RenderGPUDevice_GetDepthStencilFormat();

            s_hd2d.pipTierBBlit = SDL_CreateGPUGraphicsPipeline(device, &pipInfo);
            if (s_hd2d.pipTierBBlit == nullptr)
            {
                Error(
                    Renderer,
                    "HD2DGpuPipelines: Tier B background composite pipeline failed: %s",
                    SDL_GetError());
            }
        }
    }
#endif
    return true;
}

static float EstimateWorldLightElevationPx(uint8_t lightId, uint16_t graphic)
{
    // Street lampposts (0x0B20..0x0B25): lantern glass sits ~74 px above tile base (tall pole).
    if (graphic >= 0x0B20u && graphic <= 0x0B25u)
    {
        return 74.0f;
    }
    // Architectural window/door shafts (lightId 3..14) and wall sconces/torches/lanterns.
    if ((lightId >= 3u && lightId <= 14u) ||
        (graphic >= 0x09FBu && graphic <= 0x0A25u) || graphic == 0x0F6Bu)
    {
        return 34.0f;
    }
    // Braziers, campfires, candles, fireplaces, and spell effects elevated above floor plane.
    return 24.0f;
}

static void CollectTierBMergedPointLights(
    const DioramaOrthoCameraState &cam,
    float worldDepthRef,
    uint32_t ticksMs,
    float daylightScale,
    bool isDungeon,
    std::vector<DioramaPointLight> &outLights)
{
    (void)worldDepthRef;
    outLights.clear();

    // Viewport-cull off-screen point lights (with generous radius + Z-shear margin for froxel glow)
    // so dense towns like Britain only shade & inject visible lights into DeferredPbr + FroxelFog.
    const bool canViewportCull = (cam.viewportWidth > 0 && cam.viewportHeight > 0);
    const float vpW = canViewportCull ? float(cam.viewportWidth) : 0.0f;
    const float vpH = canViewportCull ? float(cam.viewportHeight) : 0.0f;
    const float safeScale = (std::fabs(cam.sceneScale) > 1e-4f) ? std::fabs(cam.sceneScale) : 1.0f;
    const float spanFactor = std::max(safeScale, 1.0f / safeScale);
    const float camCenterX = cam.worldOriginPxX + float(cam.viewportX) + vpW * 0.5f;
    const float camCenterY = cam.worldOriginPxY + float(cam.viewportY) + vpH * 0.5f;
    const float halfVisW = vpW * 0.5f * spanFactor;
    const float halfVisH = vpH * 0.5f * spanFactor;

    // Boost warm hearth/lantern/torch pools gracefully at dusk, night, and inside dungeons
    // while keeping a warm, clearly visible golden pool around lampposts in daytime.
    const float duskBoost = isDungeon ? 1.48f : (1.15f + (1.0f - ClampF(daylightScale, 0.0f, 1.0f)) * 0.35f);
    // Attenuate architectural window light shafts (lightId 3..14) in full noon daylight so they
    // never blow out sunlit exterior plaster walls or steal torch shadow-atlas slots from lampposts.
    const float windowScale = isDungeon ? 0.65f : (0.78f - ClampF(daylightScale, 0.0f, 1.0f) * 0.66f);

    // 1. Scene torches / braziers / lampposts / world lights from HD2DLighting
    size_t rawLightCount = 0u;
    const HD2DPointLight *rawLights = HD2DLighting_GetLights(&rawLightCount);
    if (rawLights != nullptr && rawLightCount > 0u)
    {
        for (size_t i = 0u; i < rawLightCount && outLights.size() < kDioramaMaxPointLights; ++i)
        {
            const HD2DPointLight &lt = rawLights[i];
            if (lt.radius <= 1.0f || lt.intensity <= 0.001f)
            {
                continue;
            }
            const bool isWindowShaft =
                (lt.kind == HD2DLightKind_World) && (lt.lightId >= 3u && lt.lightId <= 14u);
            const float flicker = HD2DLighting_ComputeFlickerMultiplier(
                lt.flickerPhase, lt.flickerAmp, lt.flickerSpeed, ticksMs);
            DioramaPointLight dl;
            // True metric-3D world coordinates matching DioramaAoGi_ToMetric3D / deferred_pbr.metal:
            //   X = (tx - ty) * 22, Y = (tx + ty) * 22 (un-sheared ground footprint),
            //   Z = 4 * tileZ + lampHeightPx (true vertical elevation in pixels).
            dl.worldX = float((int(lt.worldX) - int(lt.worldY)) * 22);
            dl.worldY = float((int(lt.worldX) + int(lt.worldY)) * 22);
            dl.worldZ = float(lt.worldZ) * 4.0f + EstimateWorldLightElevationPx(lt.lightId, lt.graphic);
            dl.radius = std::max(lt.radius, 64.0f);
            if (canViewportCull)
            {
                const float screenYWorld = dl.worldY - dl.worldZ;
                if (std::fabs(dl.worldX - camCenterX) > (halfVisW + dl.radius + 160.0f) ||
                    std::fabs(screenYWorld - camCenterY) > (halfVisH + dl.radius + 220.0f))
                {
                    continue;
                }
            }
            if (isWindowShaft)
            {
                // Warm candlelit window spill at dusk/night; subtle in noon daylight.
                dl.r = 1.00f;
                dl.g = 0.84f;
                dl.b = 0.58f;
                dl.intensity = ClampF(lt.intensity * windowScale * 3.14159265f, 0.05f, 4.5f);
            }
            else
            {
                dl.r = lt.r;
                dl.g = lt.g;
                dl.b = lt.b;
                // Scale by pi to compensate the Lambertian 1/pi BRDF divisor so Tier B lampposts
                // and torches cast lush warm golden pools onto grass, NPCs, walls, and cobblestones.
                dl.intensity = ClampF(lt.intensity * flicker * duskBoost * 3.14159265f, 0.25f, 18.0f);
            }
            outLights.push_back(dl);
        }
    }

    // 2. Localized 32 B PBR spell VFX point lights from MOD-042 GpuParticleCompute
    const uint32_t spellLightCount = s_hd2d.gpuParticles.GetActiveLightCount();
    const GpuParticleLightRecord *spellLights = s_hd2d.gpuParticles.GetActiveLights();
    if (spellLights != nullptr && spellLightCount > 0u)
    {
        for (uint32_t i = 0u; i < spellLightCount && outLights.size() < kDioramaMaxPointLights; ++i)
        {
            const GpuParticleLightRecord &sl = spellLights[i];
            if (sl.radius <= 1.0f || sl.intensity <= 0.001f)
            {
                continue;
            }
            if (canViewportCull)
            {
                const float screenYWorld = sl.worldY - sl.worldZ;
                if (std::fabs(sl.worldX - camCenterX) > (halfVisW + sl.radius + 160.0f) ||
                    std::fabs(screenYWorld - camCenterY) > (halfVisH + sl.radius + 220.0f))
                {
                    continue;
                }
            }
            DioramaPointLight dl;
            dl.worldX = sl.worldX;
            dl.worldY = sl.worldY;
            dl.worldZ = sl.worldZ;
            dl.radius = sl.radius;
            dl.r = sl.r;
            dl.g = sl.g;
            dl.b = sl.b;
            dl.intensity = sl.intensity;
            outLights.push_back(dl);
        }
    }
}

#if defined(XUO_ASSISTANT)
static void QueryTierBRuntimeInfoForSettingsHud(
    xuoassist::hud::ModernSettingsRuntimeInfo *outInfo)
{
    if (outInfo == nullptr)
    {
        return;
    }
    const int tier = HD2DGpuPipelines_GetActiveRendererTier();
    const int mode = HD2DGpuPipelines_GetActiveUpscalerMode();
    const bool isGpu = Render_IsGPUBackend();
    const UpscalerResolutionResult res = ResolveEffectiveUpscaler(tier, mode, isGpu);

    outInfo->isGpuBackend = isGpu;
    outInfo->hd2dActive = HD2DPassHost_IsActive();
    outInfo->activeRendererTier = tier;
    outInfo->effectiveUpscalerName = res.effectiveName;
    outInfo->upscalerStatusReason = res.statusReason;
    outInfo->activeUpscalerPassName = s_hd2d.lastCompositeUpscalerLabel;
    outInfo->fellBack = res.fellBack;
    outInfo->tierBActive = HD2DGpuPipelines_IsTierBDioramaWorldActive();
    outInfo->tierBVramBytes = HD2DGpuPipelines_GetTierBTotalVramBytes();
    outInfo->tierBUpscalerVramBytes =
        (s_hd2d.tierBHdrUpscaler ? s_hd2d.tierBHdrUpscaler->GetAllocatedBytes() : 0ull) +
        (s_hd2d.tierBPostFsrUpscaler ? s_hd2d.tierBPostFsrUpscaler->GetAllocatedBytes() : 0ull);
    outInfo->sceneWidth = s_hd2d.lastCompositeSrcW;
    outInfo->sceneHeight = s_hd2d.lastCompositeSrcH;
    outInfo->outputWidth = s_hd2d.lastCompositeDstW;
    outInfo->outputHeight = s_hd2d.lastCompositeDstH;
}
#endif

} // namespace

void HD2DGpuPipelines_RegisterTierBPreWorldHook(HD2DTierBPreWorldHookFn fn, void *userData)
{
    s_hd2d.tierBPreWorldHook = fn;
    s_hd2d.tierBPreWorldUserData = userData;
}

void HD2DGpuPipelines_RegisterTierBWorldPassHook(HD2DTierBWorldPassHookFn fn, void *userData)
{
    s_hd2d.tierBWorldPassHook = fn;
    s_hd2d.tierBWorldPassUserData = userData;
}

void HD2DGpuPipelines_RegisterTierBShadowPassHook(HD2DTierBShadowPassHookFn fn, void *userData)
{
    s_hd2d.tierBShadowPassHook = fn;
    s_hd2d.tierBShadowPassUserData = userData;
}

void HD2DGpuPipelines_RegisterTierBFroxelFogHook(HD2DTierBFroxelFogHookFn fn, void *userData)
{
    s_hd2d.tierBFroxelFogHook = fn;
    s_hd2d.tierBFroxelFogUserData = userData;
}

void HD2DGpuPipelines_RegisterTierBParticleComputeHook(
    HD2DTierBParticleComputeHookFn fn, void *userData)
{
    s_hd2d.tierBParticleComputeHook = fn;
    s_hd2d.tierBParticleComputeUserData = userData;
}

void HD2DGpuPipelines_RegisterTierBUpscalerHook(HD2DTierBUpscalerHookFn fn, void *userData)
{
    s_hd2d.tierBUpscalerHook = fn;
    s_hd2d.tierBUpscalerUserData = userData;
}

int HD2DGpuPipelines_GetActiveRendererTier()
{
#if defined(XUO_ASSISTANT)
    return xuoassist::g_ModernConfig.RendererTier;
#else
    return kDioramaRendererTierClassic;
#endif
}

int HD2DGpuPipelines_GetActiveUpscalerMode()
{
#if defined(XUO_ASSISTANT)
    return xuoassist::g_ModernConfig.UpscalerMode;
#else
    return 1; // MMpx default
#endif
}

bool HD2DGpuPipelines_ShouldCollectDioramaChunks()
{
    return Render_IsGPUBackend() && s_hd2d.initialized &&
           HD2DGpuPipelines_GetActiveRendererTier() == kDioramaRendererTierB_Diorama;
}

bool HD2DGpuPipelines_IsTierBDioramaWorldActive()
{
    return HD2DGpuPipelines_ShouldCollectDioramaChunks() && s_hd2d.dioramaWorldPass.IsReady() &&
           s_hd2d.dioramaGBuffer.IsAllocated() && s_hd2d.hasSceneCtx;
}

bool HD2DGpuPipelines_ShouldSuppress2DTerrainAndWalls()
{
    // Keep all authentic UO textured terrain, floors, walls, and roofs visible in sceneFb!
    // Tier B's DioramaWorldPass builds matching 3D G-Buffer geometry + 2048^2 shadow maps
    // + froxel volumetric fog + 100k depth-colliding GPU particles, and DeferredPbrLighting
    // shades the real textured UO scene with full Cook-Torrance GGX PBR lighting & shadows.
    return false;
}

void HD2DGpuPipelines_SetTierBDeferredCompositeActive(bool active)
{
    s_hd2d.tierBDeferredCompositeActive = active;
}

bool HD2DGpuPipelines_EnsureTierBResources(uint32_t width, uint32_t height)
{
    SDL_GPUDevice *device = RenderGPUDevice_GetDevice();
    const int tier = HD2DGpuPipelines_GetActiveRendererTier();
    if (tier != kDioramaRendererTierB_Diorama || width == 0u || height == 0u)
    {
        HD2DGpuPipelines_ReleaseTierBResources();
        return false;
    }
    if (device == nullptr)
    {
        return false;
    }

    const uint32_t prevGen = s_hd2d.dioramaGBuffer.GetResizeGeneration();
    if (!s_hd2d.dioramaGBuffer.EnsureAllocated(device, width, height, tier))
    {
        return false;
    }
    if (s_hd2d.dioramaGBuffer.GetResizeGeneration() != prevGen)
    {
        s_hd2d.motionPass.RequestHistoryReset();
        s_hd2d.froxelFog.InvalidateHistory();
    }
    if (!s_hd2d.dioramaWorldPass.IsReady())
    {
        if (!s_hd2d.dioramaWorldPass.Init(device))
        {
            return false;
        }
    }
    if (!s_hd2d.motionPass.IsReady())
    {
        if (!s_hd2d.motionPass.Init(device))
        {
            return false;
        }
    }

#if defined(XUO_DIORAMA_HAS_LIGHTING_METALLIB)
    if (!s_hd2d.shadowMapPass.IsReady())
    {
        s_hd2d.shadowMapPass.Init(device, kDioramaShadowsMetallib, kDioramaShadowsMetallib_size);
    }
    if (s_hd2d.shadowMapPass.IsReady())
    {
        s_hd2d.shadowMapPass.EnsureAllocated(device, tier);
    }

    if (!s_hd2d.froxelFog.IsReady())
    {
        s_hd2d.froxelFog.Init(device, kDioramaFroxelFogMetallib, kDioramaFroxelFogMetallib_size);
    }
    if (s_hd2d.froxelFog.IsReady())
    {
        s_hd2d.froxelFog.EnsureAllocated(device, width, height, tier);
    }

    if (!s_hd2d.dioramaAoGi.IsReady())
    {
        s_hd2d.dioramaAoGi.Init(device, kDioramaAoGiMetallib, kDioramaAoGiMetallib_size);
    }
    if (s_hd2d.dioramaAoGi.IsReady())
    {
        s_hd2d.dioramaAoGi.EnsureAllocated(device, width, height, tier);
    }

    if (!s_hd2d.deferredPbr.IsReady())
    {
        s_hd2d.deferredPbr.Init(
            device,
            kDioramaDeferredPbrMetallib,
            kDioramaDeferredPbrMetallib_size,
            SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
    }
#endif

#if defined(XUO_DIORAMA_HAS_PARTICLES_METALLIB)
    if (!s_hd2d.gpuParticles.IsInitialized())
    {
        s_hd2d.gpuParticles.Init(
            device,
            kDioramaParticlesSimMetallib,
            kDioramaParticlesSimMetallib_size,
            kDioramaParticlesRenderMetallib,
            kDioramaParticlesRenderMetallib_size,
            SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
            SDL_GPU_TEXTUREFORMAT_D32_FLOAT);
    }
    if (s_hd2d.gpuParticles.IsInitialized())
    {
        s_hd2d.gpuParticles.EnsureAllocated(device, tier);
    }
#endif

    if (!EnsureTierBLitTargetAndBlitPipeline(device, width, height))
    {
        return false;
    }

    if (!s_hd2d.tierBHdrUpscaler)
    {
        s_hd2d.tierBHdrUpscaler = CreateUpscaler(UpscalerBackendKind::FSR1);
        if (s_hd2d.tierBHdrUpscaler)
        {
            s_hd2d.tierBHdrUpscaler->Init(device);
        }
    }

    return true;
}

void HD2DGpuPipelines_ReleaseTierBResources()
{
    SDL_GPUDevice *device = RenderGPUDevice_GetDevice();
    s_hd2d.dioramaWorldPass.Shutdown(device);
    s_hd2d.dioramaGBuffer.Release(device);
    s_hd2d.shadowMapPass.ReleaseResources(device);
    s_hd2d.froxelFog.ReleaseResources(device);
    s_hd2d.dioramaAoGi.ReleaseResources(device);
    s_hd2d.gpuParticles.Release(device);
    if (s_hd2d.tierBHdrUpscaler)
    {
        s_hd2d.tierBHdrUpscaler->ReleaseResources(device);
    }
    if (s_hd2d.tierBPostFsrUpscaler)
    {
        s_hd2d.tierBPostFsrUpscaler->ReleaseResources(device);
    }
    if (device != nullptr && s_hd2d.tierBLitColorTex != nullptr)
    {
        SDL_ReleaseGPUTexture(device, s_hd2d.tierBLitColorTex);
    }
    s_hd2d.tierBLitColorTex = nullptr;
    s_hd2d.tierBLitW = 0u;
    s_hd2d.tierBLitH = 0u;
    s_hd2d.tierBActiveCompositeTex = nullptr;
    s_hd2d.tierBOutputReadyThisFrame = false;
    s_hd2d.tierBDeferredCompositeActive = false;
    s_hd2d.tierBPrePassesReady = false;
    s_hd2d.tierBShadowsOk = false;
    s_hd2d.tierBFroxelOk = false;
    s_hd2d.tierBParticlesSimOk = false;
    s_hd2d.tierBFrameWidth = 0u;
    s_hd2d.tierBFrameHeight = 0u;
    s_hd2d.motionPass.RequestHistoryReset();
    s_hd2d.tierBLoggedExec = false;
    s_hd2d.tierBWorldPassLogged = false;
    s_hd2d.tierBFullPipelineLogged = false;
}

void HD2DGpuPipelines_RequestTierBHistoryReset()
{
    s_hd2d.motionPass.RequestHistoryReset();
    s_hd2d.froxelFog.InvalidateHistory();
}

DioramaGBuffer *HD2DGpuPipelines_GetDioramaGBuffer()
{
    return &s_hd2d.dioramaGBuffer;
}

MotionVectorPass *HD2DGpuPipelines_GetMotionVectorPass()
{
    return &s_hd2d.motionPass;
}

DioramaWorldPass *HD2DGpuPipelines_GetDioramaWorldPass()
{
    return &s_hd2d.dioramaWorldPass;
}

ShadowMapPass *HD2DGpuPipelines_GetShadowMapPass()
{
    return &s_hd2d.shadowMapPass;
}

FroxelVolumetricFog *HD2DGpuPipelines_GetFroxelVolumetricFog()
{
    return &s_hd2d.froxelFog;
}

DeferredPbrLighting *HD2DGpuPipelines_GetDeferredPbrLighting()
{
    return &s_hd2d.deferredPbr;
}

GpuParticleCompute *HD2DGpuPipelines_GetGpuParticleCompute()
{
    return &s_hd2d.gpuParticles;
}

uint64_t HD2DGpuPipelines_GetTierBGBufferBytes()
{
    return s_hd2d.dioramaGBuffer.GetAllocatedBytes();
}

uint64_t HD2DGpuPipelines_GetTierBChunkCacheBytes()
{
    return s_hd2d.dioramaWorldPass.GetTotalCacheBytes();
}

uint64_t HD2DGpuPipelines_GetTierBTotalVramBytes()
{
    uint64_t total = s_hd2d.dioramaGBuffer.GetAllocatedBytes() +
                     s_hd2d.dioramaWorldPass.GetGpuCacheBytes() +
                     s_hd2d.shadowMapPass.GetAllocatedBytes() +
                     s_hd2d.froxelFog.GetAllocatedBytes() +
                     s_hd2d.dioramaAoGi.GetAllocatedBytes() +
                     s_hd2d.gpuParticles.GetAllocatedBytes();
    if (s_hd2d.tierBLitColorTex != nullptr)
    {
        total += uint64_t(s_hd2d.tierBLitW) * uint64_t(s_hd2d.tierBLitH) * 8ull;
    }
    if (s_hd2d.tierBHdrUpscaler)
    {
        total += s_hd2d.tierBHdrUpscaler->GetAllocatedBytes();
    }
    if (s_hd2d.tierBPostFsrUpscaler)
    {
        total += s_hd2d.tierBPostFsrUpscaler->GetAllocatedBytes();
    }
    return total;
}

UpscalerResolutionResult HD2DGpuPipelines_GetEffectiveUpscalerStatus()
{
    return ResolveEffectiveUpscaler(
        HD2DGpuPipelines_GetActiveRendererTier(),
        HD2DGpuPipelines_GetActiveUpscalerMode(),
        Render_IsGPUBackend());
}

void HD2DGpuPipelines_SetDioramaCameraCutaway(
    int32_t maxDrawZ,
    bool noDrawRoof,
    uint32_t teleportGen,
    float camFracX,
    float camFracY,
    float worldDepthRef)
{
    s_hd2d.tierBMaxDrawZ = maxDrawZ;
    s_hd2d.tierBNoDrawRoof = noDrawRoof;
    s_hd2d.tierBTeleportGen = teleportGen;
    s_hd2d.tierBCamFracX = camFracX;
    s_hd2d.tierBCamFracY = camFracY;
    s_hd2d.tierBWorldDepthRef = worldDepthRef;
}

void HD2DGpuPipelines_BeginDioramaVisibleChunks(
    uint8_t mapIndex, int32_t maxDrawZ, bool noDrawRoof)
{
    if (!HD2DGpuPipelines_ShouldCollectDioramaChunks())
    {
        return;
    }
    s_hd2d.dioramaWorldPass.BeginVisibleChunkSet(mapIndex, maxDrawZ, noDrawRoof);
}

bool HD2DGpuPipelines_NeedsDioramaChunkBuild(
    const DioramaChunkKey &key, uint32_t contentSignature)
{
    if (!HD2DGpuPipelines_ShouldCollectDioramaChunks())
    {
        return false;
    }
    return s_hd2d.dioramaWorldPass.NeedsChunkBuild(key, contentSignature);
}

void HD2DGpuPipelines_SubmitDioramaChunk(const DioramaChunkInput &input)
{
    if (!HD2DGpuPipelines_ShouldCollectDioramaChunks())
    {
        return;
    }
    s_hd2d.dioramaWorldPass.SubmitChunk(input);
}

void HD2DGpuPipelines_EndDioramaVisibleChunks()
{
    if (!HD2DGpuPipelines_ShouldCollectDioramaChunks())
    {
        return;
    }
    s_hd2d.dioramaWorldPass.EndVisibleChunkSet();
}

bool HD2DGpuPipelines_ExecuteTierBPasses(
    SDL_GPUCommandBuffer *cmdBuf,
    uint32_t width,
    uint32_t height,
    const DioramaOrthoCameraState &cam,
    SDL_GPUTexture *sceneColor,
    SDL_GPUTexture *sceneDepthStencil)
{
    // Minor #2: Always clear per-frame composite state before any early return so a failed
    // resize/init can never leave a stale texture handle or suppress 2D terrain into a black void.
    s_hd2d.tierBOutputReadyThisFrame = false;
    s_hd2d.tierBActiveCompositeTex = nullptr;
    s_hd2d.tierBPrePassesReady = false;
    s_hd2d.tierBShadowsOk = false;
    s_hd2d.tierBFroxelOk = false;
    s_hd2d.tierBParticlesSimOk = false;
    HD2DGpuPipelines_SetTierBDeferredCompositeActive(false);

    if (cmdBuf == nullptr || width == 0u || height == 0u)
    {
        return false;
    }
    const int tier = HD2DGpuPipelines_GetActiveRendererTier();
    if (tier != kDioramaRendererTierB_Diorama)
    {
        HD2DGpuPipelines_ReleaseTierBResources();
        return false;
    }
    if (!HD2DGpuPipelines_EnsureTierBResources(width, height))
    {
        return false;
    }

    SDL_GPUDevice *device = RenderGPUDevice_GetDevice();
    SDL_GPUSampler *nearestSampler = RenderGPUDevice_GetNearestSampler();
    if (device == nullptr || nearestSampler == nullptr)
    {
        return false;
    }

    HD2DTierBFrameContext tbCtx = {};
    tbCtx.device = device;
    tbCtx.cmdBuf = cmdBuf;
    tbCtx.sceneColor = sceneColor;
    tbCtx.sceneDepthStencil = sceneDepthStencil;
    tbCtx.lightmap = s_hd2d.lightmapTex;
    tbCtx.sceneWidth = width;
    tbCtx.sceneHeight = height;
    tbCtx.frameDesc = s_hd2d.hasSceneCtx ? &s_hd2d.sceneCtx.frameDesc : nullptr;
    tbCtx.gbuffer = &s_hd2d.dioramaGBuffer;
    tbCtx.motionPass = &s_hd2d.motionPass;
    tbCtx.worldPass = &s_hd2d.dioramaWorldPass;
    tbCtx.shadowPass = &s_hd2d.shadowMapPass;
    tbCtx.froxelFog = &s_hd2d.froxelFog;
    tbCtx.deferredPbr = &s_hd2d.deferredPbr;
    tbCtx.particleCompute = &s_hd2d.gpuParticles;
    tbCtx.upscaler = s_hd2d.tierBHdrUpscaler.get();
    tbCtx.litDioramaColor = s_hd2d.tierBLitColorTex;
    tbCtx.rendererTier = tier;
    tbCtx.upscalerMode = HD2DGpuPipelines_GetActiveUpscalerMode();

    const uint32_t nowTicksMs = s_hd2d.lastKnownTicksMs;
    float dtSec = 1.0f / 60.0f;
    if (s_hd2d.tierBLastTicksMs != 0u && nowTicksMs > s_hd2d.tierBLastTicksMs)
    {
        dtSec = ClampF(float(nowTicksMs - s_hd2d.tierBLastTicksMs) * 0.001f, 0.001f, 0.05f);
    }
    s_hd2d.tierBLastTicksMs = nowTicksMs;
    const float timeSeconds = float(nowTicksMs) * 0.001f;

    // Derive motivated sun, sky/ground hemisphere ambient, and froxel fog parameters ahead of
    // point-light collection so lampposts, torches, and window shafts scale accurately by time-of-day.
    DioramaSunShadowConfig sunCfg;
    DioramaFroxelFogSettings fogCfg;
    DioramaDeferredLightingParams pbrCfg;
    float daylightScale = 1.0f;
    bool isDungeonScene = false;
    if (s_hd2d.hasSceneCtx)
    {
        const HD2DGpuSceneContext &sc = s_hd2d.sceneCtx;
        HD2DShadowContext shCtx;
        shCtx.visualPreset = sc.frameDesc.visualPreset;
        shCtx.serverHour = sc.serverHour;
        shCtx.serverMinute = sc.serverMinute;
        shCtx.lightLevel = sc.lightLevel;
        shCtx.personalLightLevel = sc.personalLightLevel;
        shCtx.mapIndex = sc.mapIndex;
        shCtx.playerX = sc.playerX;
        shCtx.playerY = sc.playerY;
        const HD2DSunAndRimState sunAndRim = HD2DShadows_ComputeSunAndRim(shCtx);
        // Pass HD2DShadows_ComputeSunAndRim's Y-down aligned North sun vector un-negated so
        // Tier B 3D PCSS building/tree shadows and Pass 1b mobile shadows cast parallel
        // forward-diagonally across visible courtyards and roads (not hidden behind roofs).
        sunCfg.sunDirection = glm::vec3(
            sunAndRim.sunDir[0],
            sunAndRim.sunDir[1],
            std::max(sunAndRim.sunDir[2], 0.44f));

        HD2DLightingContext lCtx;
        lCtx.visualPreset = sc.frameDesc.visualPreset;
        lCtx.lightLevel = sc.lightLevel;
        lCtx.personalLightLevel = sc.personalLightLevel;
        lCtx.mapIndex = sc.mapIndex;
        lCtx.darkNights = sc.darkNights;
        lCtx.playerX = sc.playerX;
        lCtx.playerY = sc.playerY;
        const HD2DAmbientColor amb = HD2DLighting_ComputeAmbient(lCtx);
        isDungeonScene = HD2DLighting_IsDungeonCoord(sc.mapIndex, sc.playerX, sc.playerY);
        const float ambLuma =
            ClampF(amb.r * 0.2126f + amb.g * 0.7152f + amb.b * 0.0722f, 0.08f, 1.0f);
        daylightScale = isDungeonScene ? 0.06f : ClampF((ambLuma - 0.14f) * 1.38f, 0.0f, 1.0f);

        // SOTA HD-2D lighting palette (accounting for 1/pi Lambertian BRDF):
        //   - Daylight: warm golden key sun (1.00, 0.92, 0.78) at ~4.65x vs luminous cool sapphire
        //     sky hemisphere (0.28, 0.42, 0.66) + warm bounced earth ground fill (0.25, 0.21, 0.17)
        //     for genuine 3.5:1-4.5:1 sunlit-vs-shadow contrast.
        //   - Dusk/Dawn: rich golden-amber sunset transition.
        //   - Night/Dungeon: silvery cool moonlight & readable slate-indigo ambient so silhouettes stay clear.
        const glm::vec3 daySky(0.28f, 0.42f, 0.66f);
        const glm::vec3 nightSky(0.11f, 0.17f, 0.29f);
        const glm::vec3 dayGround(0.25f, 0.21f, 0.17f);
        const glm::vec3 nightGround(0.08f, 0.09f, 0.13f);
        pbrCfg.skyAmbientColor = glm::mix(nightSky, daySky, daylightScale);
        pbrCfg.groundAmbientColor = glm::mix(nightGround, dayGround, daylightScale);
        pbrCfg.ambientIntensity = isDungeonScene ? 0.48f : (0.50f + 0.12f * daylightScale);

        if (isDungeonScene)
        {
            pbrCfg.sunColor = glm::vec3(0.54f, 0.68f, 0.92f);
            pbrCfg.sunIntensity = 0.22f;
        }
        else if (sunAndRim.isNight || daylightScale < 0.18f)
        {
            pbrCfg.sunColor = glm::vec3(0.58f, 0.74f, 1.00f);
            pbrCfg.sunIntensity = 1.15f;
        }
        else
        {
            const float duskT = ClampF((daylightScale - 0.18f) / 0.55f, 0.0f, 1.0f);
            pbrCfg.sunColor = glm::mix(
                glm::vec3(1.00f, 0.74f, 0.48f), glm::vec3(1.00f, 0.92f, 0.78f), duskT);
            pbrCfg.sunIntensity = 4.65f * (0.35f + 0.65f * daylightScale);
        }
        pbrCfg.fogContribution = isDungeonScene ? 0.85f : 0.60f;

        fogCfg.dungeonMode = isDungeonScene;
        if (isDungeonScene)
        {
            fogCfg.baseDensity = 0.00048f;
            fogCfg.dungeonHeightDensity = 0.00055f;
            fogCfg.ambientFogIntensity = 0.050f;
            fogCfg.sunIntensity = 0.35f;
            fogCfg.fogAlbedo = glm::vec3(0.50f, 0.58f, 0.72f);
        }
        else if (sc.frameDesc.visualPreset == HD2D_VISUAL_PRESET_GOTHIC_CHIAROSCURO)
        {
            pbrCfg.skyAmbientColor *= 0.86f;
            pbrCfg.groundAmbientColor *= 0.84f;
            pbrCfg.ambientIntensity = 0.50f;
            pbrCfg.sunIntensity *= 0.88f;
            fogCfg.baseDensity = 0.00032f;
            fogCfg.dungeonHeightDensity = 0.00028f;
            fogCfg.ambientFogIntensity = 0.035f;
            fogCfg.sunIntensity = 1.35f * std::max(daylightScale, 0.15f);
            fogCfg.fogAlbedo = glm::vec3(0.56f, 0.64f, 0.78f);
        }
        else
        {
            // Clear sunlit outdoor atmosphere with subtle volumetric god-rays & torch halos.
            fogCfg.baseDensity = 0.00018f;
            fogCfg.dungeonHeightDensity = 0.00012f;
            fogCfg.ambientFogIntensity = 0.022f;
            fogCfg.sunIntensity = 1.25f * std::max(daylightScale, 0.15f);
        }
    }

    // -----------------------------------------------------------------------
    // Major #3: Strict Copy-Before-Render Hoisting (BEFORE Stage 1!)
    // Tick localized PBR spell particle lights, merge with scene torches,
    // stage SSBO light arrays, and hoist ALL Tier B GPU buffer uploads in a
    // single SDL_GPUCopyPass strictly before any Tier B render/compute pass.
    // -----------------------------------------------------------------------
    s_hd2d.gpuParticles.TickLights(dtSec);
    CollectTierBMergedPointLights(
        cam, s_hd2d.tierBWorldDepthRef, nowTicksMs, daylightScale, isDungeonScene, s_hd2d.tierBPointLights);
    const DioramaPointLight *mergedLightsPtr =
        s_hd2d.tierBPointLights.empty() ? nullptr : s_hd2d.tierBPointLights.data();
    const uint32_t mergedLightCount = uint32_t(s_hd2d.tierBPointLights.size());

    s_hd2d.froxelFog.StagePointLights(mergedLightsPtr, mergedLightCount);
    s_hd2d.deferredPbr.StagePointLights(mergedLightsPtr, mergedLightCount);

    // Emit world-fixture 3D GPU particles (lamppost moths, brazier embers, rising heat wisps,
    // candle micro-motes, moongate wisps) before the hoisted copy pass uploads pending spawns.
    if (s_hd2d.warmedUp && s_hd2d.gpuParticles.IsAllocated())
    {
        size_t fxLightCount = 0u;
        const HD2DPointLight *fxLights = HD2DLighting_GetLights(&fxLightCount);
        if (fxLights != nullptr && fxLightCount > 0u)
        {
            GpuWorldFixtureLightInput fxInputs[HD2D_MAX_POINT_LIGHTS];
            const uint32_t clampedCount =
                (fxLightCount > size_t(HD2D_MAX_POINT_LIGHTS)) ? uint32_t(HD2D_MAX_POINT_LIGHTS)
                                                               : uint32_t(fxLightCount);
            for (uint32_t i = 0u; i < clampedCount; ++i)
            {
                const HD2DPointLight &src = fxLights[i];
                GpuWorldFixtureLightInput &dst = fxInputs[i];
                dst.screenX = src.screenX;
                dst.screenY = src.screenY;
                dst.worldX = src.worldX;
                dst.worldY = src.worldY;
                dst.worldZ = src.worldZ;
                dst.lightId = src.lightId;
                dst.graphic = src.graphic;
                dst.serial = src.serial;
                dst.r = src.r;
                dst.g = src.g;
                dst.b = src.b;
                dst.intensity = src.intensity;
                dst.lightKind = src.kind;
                dst.spriteWidthPx = 0.0f;
                dst.spriteHeightPx = 0.0f;
            }
            s_hd2d.gpuParticles.EmitWorldFixtureParticles(
                fxInputs, clampedCount, cam, s_hd2d.tierBWorldDepthRef, dtSec);
        }
    }

    const bool needTierBCopy =
        s_hd2d.dioramaWorldPass.HasPendingGpuUploads() ||
        (s_hd2d.gpuParticles.IsAllocated() && s_hd2d.gpuParticles.GetPendingSpawnCount() > 0u) ||
        (s_hd2d.froxelFog.IsAllocated() && s_hd2d.froxelFog.HasPendingLightUpload()) ||
        (s_hd2d.deferredPbr.IsReady() && s_hd2d.deferredPbr.HasPendingLightUpload());
    if (needTierBCopy)
    {
        SDL_GPUCopyPass *tbCopy = SDL_BeginGPUCopyPass(cmdBuf);
        if (tbCopy != nullptr)
        {
            if (s_hd2d.dioramaWorldPass.HasPendingGpuUploads())
            {
                s_hd2d.dioramaWorldPass.UploadDirtyChunks(device, tbCopy);
            }
            if (s_hd2d.gpuParticles.IsAllocated() && s_hd2d.gpuParticles.GetPendingSpawnCount() > 0u)
            {
                s_hd2d.gpuParticles.UploadPendingSpawns(tbCopy);
            }
            if (s_hd2d.froxelFog.IsAllocated() && s_hd2d.froxelFog.HasPendingLightUpload())
            {
                s_hd2d.froxelFog.UploadStagedPointLights(device, tbCopy);
            }
            if (s_hd2d.deferredPbr.IsReady() && s_hd2d.deferredPbr.HasPendingLightUpload())
            {
                s_hd2d.deferredPbr.UploadStagedPointLights(device, tbCopy);
            }
            SDL_EndGPUCopyPass(tbCopy);
        }
    }

    // Stage 1: Populate the 4-MRT + D32_FLOAT PBR G-Buffer via MOD-040 DioramaWorldPass
    //          (or custom override hook if registered).
    if (s_hd2d.tierBWorldPassHook != nullptr)
    {
        s_hd2d.dioramaWorldPass.RefreshActiveDrawList();
        s_hd2d.tierBWorldPassHook(tbCtx, s_hd2d.tierBWorldPassUserData);
    }
    else if (s_hd2d.dioramaWorldPass.IsReady())
    {
        const bool worldOk = s_hd2d.dioramaWorldPass.Execute(
            device, cmdBuf, s_hd2d.dioramaGBuffer, cam, s_hd2d.tierBWorldDepthRef, timeSeconds);
        if (worldOk && !s_hd2d.tierBWorldPassLogged)
        {
            s_hd2d.tierBWorldPassLogged = true;
            Info(
                Renderer,
                "MOD-040 Tier B DioramaWorldPass active: %ux%u activeChunks=%zu cachedChunks=%zu "
                "draws=%u tris=%u cacheBytes=%llu (%.2f MB)",
                width,
                height,
                s_hd2d.dioramaWorldPass.GetActiveDrawChunkCount(),
                s_hd2d.dioramaWorldPass.GetCachedChunkCount(),
                s_hd2d.dioramaWorldPass.GetLastFrameDrawCalls(),
                s_hd2d.dioramaWorldPass.GetLastFrameTriangles(),
                static_cast<unsigned long long>(s_hd2d.dioramaWorldPass.GetTotalCacheBytes()),
                double(s_hd2d.dioramaWorldPass.GetTotalCacheBytes()) / (1024.0 * 1024.0));
        }
    }
    else
    {
        s_hd2d.dioramaGBuffer.ClearAll(cmdBuf);
    }

    // Stage 2: Compute orthographic 2D motion vectors (RG16F) & reactive mask (R8_UNORM)
    //          plus ADR-006 §3 #2 discontinuity history-reset bitmask.
    const uint32_t resetFlags = s_hd2d.motionPass.BeginFrame(cam, width, height);
    const bool motionOk =
        s_hd2d.motionPass.Execute(cmdBuf, s_hd2d.dioramaGBuffer, nearestSampler, true);
    tbCtx.historyResetFlags = resetFlags;

    if (motionOk && !s_hd2d.tierBLoggedExec)
    {
        s_hd2d.tierBLoggedExec = true;
        Info(
            Renderer,
            "MOD-039 Tier B MotionVectorPass active: %ux%u targets=%u bytes=%llu (%.2f MB; "
            "1440pLayout=%.2f MB) historyResetFlags=0x%x",
            width,
            height,
            kDioramaGBufferTargetCount,
            static_cast<unsigned long long>(s_hd2d.dioramaGBuffer.GetAllocatedBytes()),
            double(s_hd2d.dioramaGBuffer.GetAllocatedBytes()) / (1000.0 * 1000.0),
            double(kDioramaGBuffer1440pBytes) / (1000.0 * 1000.0),
            resetFlags);
    }

    // Stage 3: 2048^2 Texel-Snapped Ortho Sun Shadow + 2048^2 Local Torch Shadow Atlas
    bool shadowsOk = false;
    if (s_hd2d.tierBShadowPassHook != nullptr)
    {
        s_hd2d.tierBShadowPassHook(tbCtx, s_hd2d.tierBShadowPassUserData);
        shadowsOk = true;
    }
    else if (s_hd2d.shadowMapPass.IsReady() && s_hd2d.shadowMapPass.IsAllocated())
    {
        shadowsOk = s_hd2d.shadowMapPass.Execute(
            device,
            cmdBuf,
            s_hd2d.dioramaWorldPass.GetActiveDrawChunks(),
            cam,
            s_hd2d.tierBWorldDepthRef,
            sunCfg,
            mergedLightsPtr,
            mergedLightCount);
    }

    // Stage 4: 100k Indirect Compute Particle Simulation w/ D32_FLOAT Depth Bounce
    bool particlesSimOk = false;
    if (s_hd2d.tierBParticleComputeHook != nullptr)
    {
        s_hd2d.tierBParticleComputeHook(tbCtx, s_hd2d.tierBParticleComputeUserData);
        particlesSimOk = true;
    }
    else if (s_hd2d.gpuParticles.IsInitialized() && s_hd2d.gpuParticles.IsAllocated())
    {
        particlesSimOk = s_hd2d.gpuParticles.Simulate(
            cmdBuf, cam, dtSec, s_hd2d.dioramaGBuffer.GetDepth(), nearestSampler);
    }

    // Stage 5: Aspect-Derived Orthographic Froxel Volumetric Fog + Half-Res Bilateral Upsample
    bool froxelOk = false;
    if (s_hd2d.tierBFroxelFogHook != nullptr)
    {
        s_hd2d.tierBFroxelFogHook(tbCtx, s_hd2d.tierBFroxelFogUserData);
        froxelOk = true;
    }
    else if (s_hd2d.froxelFog.IsReady() && s_hd2d.froxelFog.IsAllocated())
    {
        froxelOk = s_hd2d.froxelFog.Execute(
            device,
            cmdBuf,
            s_hd2d.dioramaGBuffer,
            s_hd2d.shadowMapPass,
            cam,
            resetFlags,
            fogCfg,
            timeSeconds,
            s_hd2d.tierBWorldDepthRef);
    }

    // Stash Stages 1..5 state so ExecutePostAndComposite can run Stage 6 (DeferredPbrLighting
    // over the REAL textured UO sceneFb) + Stage 7 (3D GPU particles) right before DoF/Bloom/ACES/FSR!
    s_hd2d.tierBFrameCam = cam;
    s_hd2d.tierBFramePbrCfg = pbrCfg;
    s_hd2d.tierBFrameWidth = width;
    s_hd2d.tierBFrameHeight = height;
    s_hd2d.tierBShadowsOk = shadowsOk;
    s_hd2d.tierBFroxelOk = froxelOk;
    s_hd2d.tierBParticlesSimOk = particlesSimOk;
    s_hd2d.tierBPrePassesReady = (s_hd2d.dioramaWorldPass.GetLastFrameDrawCalls() > 0u);

    // During live gameplay (s_hd2d.warmedUp == true), Stages 6 & 7 run in ExecutePostAndComposite
    // directly over the real textured UO sceneFb (zero untextured grey polygons!).
    // During startup warm-up self-test (!s_hd2d.warmedUp), also exercise standalone Stage 6..8
    // to validate every Tier B pipeline & VRAM release under MTL_DEBUG_LAYER=1.
    if (s_hd2d.warmedUp && sceneColor == nullptr)
    {
        if (s_hd2d.tierBHdrUpscaler && s_hd2d.tierBHdrUpscaler->GetAllocatedBytes() > 0ull)
        {
            s_hd2d.tierBHdrUpscaler->ReleaseResources(device);
        }
        HD2DGpuPipelines_SetTierBDeferredCompositeActive(s_hd2d.tierBPrePassesReady);
        if (s_hd2d.tierBPrePassesReady && !s_hd2d.tierBFullPipelineLogged)
        {
            s_hd2d.tierBFullPipelineLogged = true;
            const UpscalerResolutionResult upResLive =
                ResolveEffectiveUpscaler(tier, tbCtx.upscalerMode, true);
            const uint64_t liveTierBBytes = HD2DGpuPipelines_GetTierBTotalVramBytes();
            Info(
                Renderer,
                "MOD-043 Tier B Textured PBR Pipeline active: %ux%u shadows=%d particlesSim=%d "
                "froxel=%d upscaler=%s(fallback=%d) liveTierBVram=%.2f MB "
                "(GBuf=%.2f Chunk=%.2f Shd=%.2f Frx=%.2f Prt=%.2f)",
                width,
                height,
                shadowsOk ? 1 : 0,
                particlesSimOk ? 1 : 0,
                froxelOk ? 1 : 0,
                upResLive.effectiveName,
                upResLive.fellBack ? 1 : 0,
                double(liveTierBBytes) / (1000.0 * 1000.0),
                double(s_hd2d.dioramaGBuffer.GetAllocatedBytes()) / (1000.0 * 1000.0),
                double(s_hd2d.dioramaWorldPass.GetGpuCacheBytes()) / (1000.0 * 1000.0),
                double(s_hd2d.shadowMapPass.GetAllocatedBytes()) / (1000.0 * 1000.0),
                double(s_hd2d.froxelFog.GetAllocatedBytes()) / (1000.0 * 1000.0),
                double(s_hd2d.gpuParticles.GetAllocatedBytes()) / (1000.0 * 1000.0));
        }
        return motionOk;
    }

    // Stage 6 (warm-up / standalone): Half-res GTAO + 1-Bounce SSGI + Deferred Cook-Torrance
    //          GGX PBR + Specular Roughness AA + PCSS Soft Shadows + Froxel Fog
    bool warmAoGiOk = false;
    if (s_hd2d.dioramaAoGi.IsReady() && s_hd2d.dioramaAoGi.IsAllocated() &&
        s_hd2d.dioramaGBuffer.GetAlbedo() != nullptr)
    {
        DioramaAoGiSettings aoGiCfg;
        warmAoGiOk = s_hd2d.dioramaAoGi.Execute(
            device,
            cmdBuf,
            s_hd2d.dioramaGBuffer,
            s_hd2d.dioramaGBuffer.GetAlbedo(),
            cam,
            s_hd2d.tierBWorldDepthRef,
            aoGiCfg);
    }

    bool deferredOk = false;
    if (s_hd2d.deferredPbr.IsReady() && s_hd2d.tierBLitColorTex != nullptr)
    {
        deferredOk = s_hd2d.deferredPbr.Execute(
            device,
            cmdBuf,
            s_hd2d.dioramaGBuffer,
            shadowsOk ? &s_hd2d.shadowMapPass : nullptr,
            froxelOk ? &s_hd2d.froxelFog : nullptr,
            cam,
            pbrCfg,
            s_hd2d.tierBLitColorTex,
            width,
            height,
            nullptr,
            warmAoGiOk ? &s_hd2d.dioramaAoGi : nullptr,
            s_hd2d.tierBWorldDepthRef);
    }

    // Activate deferred composite suppression ONLY when DioramaWorldPass actively rendered
    // diorama chunks AND DeferredPbrLighting produced lit pixels (never a black void!).
    const bool hasLitDiorama =
        deferredOk && (s_hd2d.dioramaWorldPass.GetLastFrameDrawCalls() > 0u);
    HD2DGpuPipelines_SetTierBDeferredCompositeActive(hasLitDiorama);

    // Stage 7: Indirect Instanced HDR Particles Depth-Tested Against DioramaGBuffer D32_FLOAT
    bool particlesRenderOk = false;
    if (deferredOk && particlesSimOk && s_hd2d.gpuParticles.IsAllocated() &&
        s_hd2d.tierBLitColorTex != nullptr && s_hd2d.dioramaGBuffer.GetDepth() != nullptr)
    {
        SDL_GPUColorTargetInfo pColor = {};
        pColor.texture = s_hd2d.tierBLitColorTex;
        pColor.load_op = SDL_GPU_LOADOP_LOAD;
        pColor.store_op = SDL_GPU_STOREOP_STORE;
        pColor.cycle = false;

        SDL_GPUDepthStencilTargetInfo pDepth = s_hd2d.dioramaGBuffer.MakeDepthTarget(false);
        SDL_GPURenderPass *pPass = SDL_BeginGPURenderPass(cmdBuf, &pColor, 1u, &pDepth);
        if (pPass != nullptr)
        {
            const SDL_GPUViewport pVp = { 0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f };
            const SDL_Rect pSc = { 0, 0, int(width), int(height) };
            SDL_SetGPUViewport(pPass, &pVp);
            SDL_SetGPUScissor(pPass, &pSc);
            // Pass depthTex=nullptr so hardware D32_FLOAT depth testing runs with zero R/W hazard.
            particlesRenderOk = s_hd2d.gpuParticles.Render(
                pPass, cmdBuf, cam, width, height, nullptr, nullptr);
            SDL_EndGPURenderPass(pPass);
        }
    }

    // Stage 8: Pure-SDL_GPU Compute FSR 1.0 (Pre-EASU Spatial AA -> EASU -> Conservative RCAS)
    //          Strictly un-jittered (jitter = 0,0) so output-res upright 2D sprites stay sharp!
    const UpscalerResolutionResult upRes =
        ResolveEffectiveUpscaler(tier, tbCtx.upscalerMode, true);
    bool fsrOk = false;
    SDL_GPUTexture *finalDioramaTex = s_hd2d.tierBLitColorTex;
    if (deferredOk && upRes.usesTierBComputeUpscaler && s_hd2d.tierBHdrUpscaler &&
        s_hd2d.tierBLitColorTex != nullptr)
    {
        UpscalerDispatchDesc upDesc;
        upDesc.inputColor = s_hd2d.tierBLitColorTex;
        upDesc.outputColor = nullptr;
        upDesc.depthTexture = s_hd2d.dioramaGBuffer.GetDepth();
        upDesc.motionVectors = s_hd2d.dioramaGBuffer.GetMotionVectors();
        upDesc.reactiveMask = s_hd2d.dioramaGBuffer.GetReactiveMask();
        upDesc.inputWidth = width;
        upDesc.inputHeight = height;
        upDesc.outputWidth = width;
        upDesc.outputHeight = height;
        upDesc.sharpness = kFsr1DefaultRcasSharpness;
        upDesc.resetHistory = (resetFlags != DioramaHistoryReset_None);
        upDesc.jitterX = 0.0f;
        upDesc.jitterY = 0.0f;
        upDesc.enablePreEasuAA = true;
        upDesc.enableRcas = true;
        upDesc.inputIsHdrLinear = true;
        upDesc.unJitteredPostUpscaleSprites = true;

        fsrOk = s_hd2d.tierBHdrUpscaler->Execute(device, cmdBuf, upDesc);
        if (fsrOk && s_hd2d.tierBHdrUpscaler->GetOutputTexture() != nullptr)
        {
            finalDioramaTex = s_hd2d.tierBHdrUpscaler->GetOutputTexture();
        }
    }
    else if (s_hd2d.tierBHdrUpscaler && s_hd2d.tierBHdrUpscaler->GetAllocatedBytes() > 0ull)
    {
        s_hd2d.tierBHdrUpscaler->ReleaseResources(device);
    }

    s_hd2d.tierBActiveCompositeTex = deferredOk ? finalDioramaTex : nullptr;
    s_hd2d.tierBOutputReadyThisFrame = (s_hd2d.tierBActiveCompositeTex != nullptr);

    if (deferredOk && !s_hd2d.tierBFullPipelineLogged)
    {
        s_hd2d.tierBFullPipelineLogged = true;
        const uint64_t liveTierBBytes = HD2DGpuPipelines_GetTierBTotalVramBytes();
        Info(
            Renderer,
            "MOD-043 Tier B Full Pipeline active: %ux%u shadows=%d particles(sim=%d,rnd=%d) "
            "froxel=%d deferredPBR=%d upscaler=%s(fsr=%d,fallback=%d) "
            "liveTierBVram=%.2f MB (GBuf=%.2f Chunk=%.2f Shd=%.2f Frx=%.2f Prt=%.2f Up=%.2f)",
            width,
            height,
            shadowsOk ? 1 : 0,
            particlesSimOk ? 1 : 0,
            particlesRenderOk ? 1 : 0,
            froxelOk ? 1 : 0,
            deferredOk ? 1 : 0,
            upRes.effectiveName,
            fsrOk ? 1 : 0,
            upRes.fellBack ? 1 : 0,
            double(liveTierBBytes) / (1000.0 * 1000.0),
            double(s_hd2d.dioramaGBuffer.GetAllocatedBytes()) / (1000.0 * 1000.0),
            double(s_hd2d.dioramaWorldPass.GetGpuCacheBytes()) / (1000.0 * 1000.0),
            double(s_hd2d.shadowMapPass.GetAllocatedBytes()) / (1000.0 * 1000.0),
            double(s_hd2d.froxelFog.GetAllocatedBytes()) / (1000.0 * 1000.0),
            double(s_hd2d.gpuParticles.GetAllocatedBytes()) / (1000.0 * 1000.0),
            double(s_hd2d.tierBHdrUpscaler ? s_hd2d.tierBHdrUpscaler->GetAllocatedBytes() : 0ull) /
                (1000.0 * 1000.0));
    }

    return motionOk && deferredOk;
}

bool HD2DGpuPipelines_Init()
{
    if (s_hd2d.initialized)
    {
        return true;
    }
    if (s_hd2d.failed)
    {
        return false;
    }

    SDL_GPUDevice *device = RenderGPUDevice_GetDevice();
    if (device == nullptr)
    {
        return false;
    }

#if defined(XUO_HD2D_HAS_METALLIB)
    const SDL_GPUShaderFormat supported = SDL_GetGPUShaderFormats(device);
    if ((supported & SDL_GPU_SHADERFORMAT_METALLIB) == 0u)
    {
        Warning(
            Renderer,
            "HD2DGpuPipelines: SDL_GPU device does not advertise METALLIB format (formats=0x%x)",
            supported);
        s_hd2d.failed = true;
        return false;
    }

    // World library entry points (hd2d_world.metallib)
    s_hd2d.vsWorld = CreateMetallibShader(
        device, kHD2DWorldMetallib, kHD2DWorldMetallib_size, "vs_hd2d_world",
        SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
    s_hd2d.fsWorld = CreateMetallibShader(
        device, kHD2DWorldMetallib, kHD2DWorldMetallib_size, "fs_hd2d_world",
        SDL_GPU_SHADERSTAGE_FRAGMENT, 4, 2);
    s_hd2d.vsLight = CreateMetallibShader(
        device, kHD2DWorldMetallib, kHD2DWorldMetallib_size, "vs_hd2d_light",
        SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
    s_hd2d.fsLight = CreateMetallibShader(
        device, kHD2DWorldMetallib, kHD2DWorldMetallib_size, "fs_hd2d_light",
        SDL_GPU_SHADERSTAGE_FRAGMENT, 0, 0);
    s_hd2d.vsShadow = CreateMetallibShader(
        device, kHD2DWorldMetallib, kHD2DWorldMetallib_size, "vs_hd2d_shadow",
        SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
    s_hd2d.fsShadow = CreateMetallibShader(
        device, kHD2DWorldMetallib, kHD2DWorldMetallib_size, "fs_hd2d_shadow",
        SDL_GPU_SHADERSTAGE_FRAGMENT, 0, 1);
    s_hd2d.vsWater = CreateMetallibShader(
        device, kHD2DWorldMetallib, kHD2DWorldMetallib_size, "vs_hd2d_water",
        SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
    s_hd2d.fsWater = CreateMetallibShader(
        device, kHD2DWorldMetallib, kHD2DWorldMetallib_size, "fs_hd2d_water",
        SDL_GPU_SHADERSTAGE_FRAGMENT, 0, 1);
    s_hd2d.vsTelegraph = CreateMetallibShader(
        device, kHD2DWorldMetallib, kHD2DWorldMetallib_size, "vs_hd2d_telegraph",
        SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
    s_hd2d.fsTelegraph = CreateMetallibShader(
        device, kHD2DWorldMetallib, kHD2DWorldMetallib_size, "fs_hd2d_telegraph",
        SDL_GPU_SHADERSTAGE_FRAGMENT, 0, 1);
    s_hd2d.vsParticle = CreateMetallibShader(
        device, kHD2DWorldMetallib, kHD2DWorldMetallib_size, "vs_hd2d_particle",
        SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
    s_hd2d.fsParticle = CreateMetallibShader(
        device, kHD2DWorldMetallib, kHD2DWorldMetallib_size, "fs_hd2d_particle",
        SDL_GPU_SHADERSTAGE_FRAGMENT, 0, 0);

    // Post library entry points (hd2d_post.metallib)
    s_hd2d.vsFullscreen = CreateMetallibShader(
        device, kHD2DPostMetallib, kHD2DPostMetallib_size, "vs_hd2d_fullscreen",
        SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
    s_hd2d.fsDofLitHaze = CreateMetallibShader(
        device, kHD2DPostMetallib, kHD2DPostMetallib_size, "fs_dof_lit_haze",
        SDL_GPU_SHADERSTAGE_FRAGMENT, 2, 1);
    s_hd2d.fsDofBlur = CreateMetallibShader(
        device, kHD2DPostMetallib, kHD2DPostMetallib_size, "fs_dof_blur",
        SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 1);
    s_hd2d.fsDofCombine = CreateMetallibShader(
        device, kHD2DPostMetallib, kHD2DPostMetallib_size, "fs_dof_combine",
        SDL_GPU_SHADERSTAGE_FRAGMENT, 2, 1);
    s_hd2d.fsBloomPrefilter = CreateMetallibShader(
        device, kHD2DPostMetallib, kHD2DPostMetallib_size, "fs_bloom_prefilter",
        SDL_GPU_SHADERSTAGE_FRAGMENT, 2, 1);
    s_hd2d.fsBloomDownsample = CreateMetallibShader(
        device, kHD2DPostMetallib, kHD2DPostMetallib_size, "fs_bloom_downsample",
        SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 1);
    s_hd2d.fsBloomUpsample = CreateMetallibShader(
        device, kHD2DPostMetallib, kHD2DPostMetallib_size, "fs_bloom_upsample",
        SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 1);
    s_hd2d.fsTonemapComposite = CreateMetallibShader(
        device, kHD2DPostMetallib, kHD2DPostMetallib_size, "fs_tonemap_composite",
        SDL_GPU_SHADERSTAGE_FRAGMENT, 3, 1);
    s_hd2d.fsUpscaleNearest = CreateMetallibShader(
        device, kHD2DPostMetallib, kHD2DPostMetallib_size, "fs_upscale_nearest",
        SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 1);
    s_hd2d.fsUpscaleSharpBilinear = CreateMetallibShader(
        device, kHD2DPostMetallib, kHD2DPostMetallib_size, "fs_upscale_sharp_bilinear",
        SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 1);
    s_hd2d.fsUpscaleMmpx = CreateMetallibShader(
        device, kHD2DPostMetallib, kHD2DPostMetallib_size, "fs_upscale_mmpx",
        SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 1);

    if (s_hd2d.vsWorld == nullptr || s_hd2d.fsWorld == nullptr || s_hd2d.vsLight == nullptr ||
        s_hd2d.fsLight == nullptr || s_hd2d.vsShadow == nullptr || s_hd2d.fsShadow == nullptr ||
        s_hd2d.vsWater == nullptr || s_hd2d.fsWater == nullptr ||
        s_hd2d.vsTelegraph == nullptr || s_hd2d.fsTelegraph == nullptr ||
        s_hd2d.vsParticle == nullptr || s_hd2d.fsParticle == nullptr ||
        s_hd2d.vsFullscreen == nullptr || s_hd2d.fsDofLitHaze == nullptr ||
        s_hd2d.fsDofBlur == nullptr || s_hd2d.fsDofCombine == nullptr ||
        s_hd2d.fsBloomPrefilter == nullptr || s_hd2d.fsBloomDownsample == nullptr ||
        s_hd2d.fsBloomUpsample == nullptr || s_hd2d.fsTonemapComposite == nullptr ||
        s_hd2d.fsUpscaleNearest == nullptr || s_hd2d.fsUpscaleSharpBilinear == nullptr ||
        s_hd2d.fsUpscaleMmpx == nullptr)
    {
        HD2DGpuPipelines_Shutdown();
        s_hd2d.failed = true;
        return false;
    }

    if (!CreateStaticPipelines(device))
    {
        HD2DGpuPipelines_Shutdown();
        s_hd2d.failed = true;
        return false;
    }

    UpscalerFSR_RegisterFactory();
    UpscalerDLSS_RegisterFactory();
#if defined(XUO_ASSISTANT)
    xuoassist::hud::ModernSettingsHud_SetRuntimeQueryFn(&QueryTierBRuntimeInfoForSettingsHud);
#endif
    RegisterGpuTelegraphMirror();
    RenderGPUDevice_RegisterHD2DWorldHook(&OnHD2DWorldPreRender, nullptr);

    s_hd2d.stagedBytes.reserve(256u * 1024u);
    s_hd2d.initialized = true;
    Info(
        Renderer,
        "MOD-030 HD2DGpuPipelines initialized (offline metallib: world=%zu B, post=%zu B)",
        kHD2DWorldMetallib_size,
        kHD2DPostMetallib_size);
    return true;
#else
    s_hd2d.failed = true;
    return false;
#endif
}

void HD2DGpuPipelines_Shutdown()
{
#if defined(XUO_ASSISTANT)
    xuoassist::hud::ModernSettingsHud_SetRuntimeQueryFn(nullptr);
#endif
    RenderGPUDevice_RegisterHD2DWorldHook(nullptr, nullptr);
    UnregisterGpuTelegraphMirror();

    SDL_GPUDevice *device = RenderGPUDevice_GetDevice();
    if (device != nullptr)
    {
        SDL_WaitForGPUIdle(device);
    }

    ReleaseOffscreenTargets(device);
    HD2DGpuPipelines_ReleaseTierBResources();
    s_hd2d.motionPass.Shutdown(device);
    s_hd2d.shadowMapPass.Shutdown(device);
    s_hd2d.froxelFog.Shutdown(device);
    s_hd2d.dioramaAoGi.Shutdown(device);
    s_hd2d.deferredPbr.Shutdown(device);
    s_hd2d.gpuParticles.Shutdown(device);
    if (s_hd2d.tierBHdrUpscaler)
    {
        s_hd2d.tierBHdrUpscaler->Shutdown(device);
        s_hd2d.tierBHdrUpscaler.reset();
    }
    if (s_hd2d.tierBPostFsrUpscaler)
    {
        s_hd2d.tierBPostFsrUpscaler->Shutdown(device);
        s_hd2d.tierBPostFsrUpscaler.reset();
    }
    s_hd2d.lastCompositeSrcW = 0u;
    s_hd2d.lastCompositeSrcH = 0u;
    s_hd2d.lastCompositeDstW = 0u;
    s_hd2d.lastCompositeDstH = 0u;
    s_hd2d.lastCompositeUpscalerLabel = nullptr;
    s_hd2d.lastLoggedTierBUpscalerMode = -1;
    s_hd2d.lastLoggedTierBUpscalerLabel = nullptr;
    if (device != nullptr)
    {
        if (s_hd2d.pipTierBBlit != nullptr)
        {
            SDL_ReleaseGPUGraphicsPipeline(device, s_hd2d.pipTierBBlit);
        }
        if (s_hd2d.vsTierBBlit != nullptr)
        {
            SDL_ReleaseGPUShader(device, s_hd2d.vsTierBBlit);
        }
        if (s_hd2d.fsTierBBlit != nullptr)
        {
            SDL_ReleaseGPUShader(device, s_hd2d.fsTierBBlit);
        }
    }
    s_hd2d.pipTierBBlit = nullptr;
    s_hd2d.vsTierBBlit = nullptr;
    s_hd2d.fsTierBBlit = nullptr;
    s_hd2d.tierBPointLights.clear();
    s_hd2d.tierBLoggedIdle = false;
    s_hd2d.tierBLoggedExec = false;
    s_hd2d.tierBWorldPassLogged = false;
    s_hd2d.tierBFullPipelineLogged = false;
    ReleaseSwapchainPipelines(device);
    s_hd2d.dynamicRing.Release(device);

    auto releasePip = [device](SDL_GPUGraphicsPipeline *&p) {
        if (device != nullptr && p != nullptr)
        {
            SDL_ReleaseGPUGraphicsPipeline(device, p);
        }
        p = nullptr;
    };
    releasePip(s_hd2d.pipLight);
    releasePip(s_hd2d.pipWater);
    releasePip(s_hd2d.pipWaterReflect);
    releasePip(s_hd2d.pipTelegraph);
    releasePip(s_hd2d.pipShadowDir);
    releasePip(s_hd2d.pipShadowAo);
    releasePip(s_hd2d.pipParticleAlpha);
    releasePip(s_hd2d.pipParticleAdd);
    releasePip(s_hd2d.pipDofLitHaze);
    releasePip(s_hd2d.pipDofBlur);
    releasePip(s_hd2d.pipDofCombine);
    releasePip(s_hd2d.pipBloomPrefilter);
    releasePip(s_hd2d.pipBloomDownsample);
    releasePip(s_hd2d.pipBloomUpsample);
    releasePip(s_hd2d.pipTonemapToLdr);

    auto releaseShader = [device](SDL_GPUShader *&s) {
        if (device != nullptr && s != nullptr)
        {
            SDL_ReleaseGPUShader(device, s);
        }
        s = nullptr;
    };
    releaseShader(s_hd2d.vsWorld);
    releaseShader(s_hd2d.fsWorld);
    releaseShader(s_hd2d.vsLight);
    releaseShader(s_hd2d.fsLight);
    releaseShader(s_hd2d.vsShadow);
    releaseShader(s_hd2d.fsShadow);
    releaseShader(s_hd2d.vsWater);
    releaseShader(s_hd2d.fsWater);
    releaseShader(s_hd2d.vsTelegraph);
    releaseShader(s_hd2d.fsTelegraph);
    releaseShader(s_hd2d.vsParticle);
    releaseShader(s_hd2d.fsParticle);
    releaseShader(s_hd2d.vsFullscreen);
    releaseShader(s_hd2d.fsDofLitHaze);
    releaseShader(s_hd2d.fsDofBlur);
    releaseShader(s_hd2d.fsDofCombine);
    releaseShader(s_hd2d.fsBloomPrefilter);
    releaseShader(s_hd2d.fsBloomDownsample);
    releaseShader(s_hd2d.fsBloomUpsample);
    releaseShader(s_hd2d.fsTonemapComposite);
    releaseShader(s_hd2d.fsUpscaleNearest);
    releaseShader(s_hd2d.fsUpscaleSharpBilinear);
    releaseShader(s_hd2d.fsUpscaleMmpx);

    s_hd2d.stagedBytes.clear();
    s_hd2d.waterVerts.clear();
    s_hd2d.reflectVerts.clear();
    s_hd2d.telegraphVerts.clear();
    s_hd2d.shadowDirVerts.clear();
    s_hd2d.shadowAoVerts.clear();
    s_hd2d.lightVerts.clear();
    s_hd2d.particleVerts.clear();
    s_hd2d.initialized = false;
    s_hd2d.failed = false;
    s_hd2d.warmedUp = false;
}

bool HD2DGpuPipelines_IsReady()
{
    return s_hd2d.initialized;
}

bool HD2DGpuPipelines_EnsureTargets(uint32_t sceneW, uint32_t sceneH)
{
    if (!s_hd2d.initialized || sceneW == 0u || sceneH == 0u)
    {
        return false;
    }

    SDL_GPUDevice *device = RenderGPUDevice_GetDevice();
    if (device == nullptr)
    {
        return false;
    }

    if (s_hd2d.targetSceneW == sceneW && s_hd2d.targetSceneH == sceneH &&
        s_hd2d.lightmapTex != nullptr && s_hd2d.dofLitTex != nullptr &&
        s_hd2d.dofOutTex != nullptr && s_hd2d.bloomMipCount > 0 &&
        s_hd2d.upscaleSrcTex != nullptr)
    {
        return EnsureSwapchainPipelines(device);
    }

    ReleaseOffscreenTargets(device);

    const SDL_GPUTextureFormat hdrFmt = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    const SDL_GPUTextureFormat ldrFmt = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;

    const uint32_t halfW = (sceneW > 1u) ? ((sceneW + 1u) / 2u) : 1u;
    const uint32_t halfH = (sceneH > 1u) ? ((sceneH + 1u) / 2u) : 1u;

    s_hd2d.lightmapTex = CreateRenderTarget2D(device, halfW, halfH, hdrFmt);
    s_hd2d.lightmapW = halfW;
    s_hd2d.lightmapH = halfH;

    s_hd2d.dofLitTex = CreateRenderTarget2D(device, sceneW, sceneH, hdrFmt);
    s_hd2d.dofOutTex = CreateRenderTarget2D(device, sceneW, sceneH, hdrFmt);
    s_hd2d.dofBlurA = CreateRenderTarget2D(device, halfW, halfH, hdrFmt);
    s_hd2d.dofBlurB = CreateRenderTarget2D(device, halfW, halfH, hdrFmt);
    s_hd2d.dofHalfW = halfW;
    s_hd2d.dofHalfH = halfH;

    s_hd2d.upscaleSrcTex = CreateRenderTarget2D(device, sceneW, sceneH, ldrFmt);
    s_hd2d.upscaleSrcW = sceneW;
    s_hd2d.upscaleSrcH = sceneH;

    if (s_hd2d.lightmapTex == nullptr || s_hd2d.dofLitTex == nullptr ||
        s_hd2d.dofOutTex == nullptr || s_hd2d.dofBlurA == nullptr ||
        s_hd2d.dofBlurB == nullptr || s_hd2d.upscaleSrcTex == nullptr)
    {
        ReleaseOffscreenTargets(device);
        return false;
    }

    uint32_t mw = (sceneW > 1u) ? (sceneW / 2u) : 1u;
    uint32_t mh = (sceneH > 1u) ? (sceneH / 2u) : 1u;
    int count = 0;
    for (int i = 0; i < kMaxBloomMips; ++i)
    {
        s_hd2d.bloomMips[i].texture = CreateRenderTarget2D(device, mw, mh, hdrFmt);
        if (s_hd2d.bloomMips[i].texture == nullptr)
        {
            ReleaseOffscreenTargets(device);
            return false;
        }
        s_hd2d.bloomMips[i].width = mw;
        s_hd2d.bloomMips[i].height = mh;
        ++count;
        if (mw <= 2u && mh <= 2u)
        {
            break;
        }
        mw = (mw > 1u) ? (mw / 2u) : 1u;
        mh = (mh > 1u) ? (mh / 2u) : 1u;
    }
    s_hd2d.bloomMipCount = count;
    s_hd2d.targetSceneW = sceneW;
    s_hd2d.targetSceneH = sceneH;
    return EnsureSwapchainPipelines(device);
}

void HD2DGpuPipelines_WarmUpIfNeeded()
{
    if (s_hd2d.warmedUp)
    {
        return;
    }
    if (!HD2DGpuPipelines_Init())
    {
        return;
    }
    if (!HD2DGpuPipelines_EnsureTargets(64u, 64u))
    {
        return;
    }

    SDL_GPUDevice *device = RenderGPUDevice_GetDevice();
    if (device == nullptr)
    {
        return;
    }

    // Exercise every Metal HD-2D pipeline (Pass 1b water/reflections/telegraphs/shadows/AO,
    // half-res HDR lightmap, alpha+additive particles, DoF/haze/MOD-028 fog, 5-level Karis/tent
    // bloom, ACES chiaroscuro tonemap, and Nearest/Sharp-Bilinear/MMpx upscalers) on a tiny
    // 64x64->128x128 offscreen scratch pass so Metal PSOs are pre-warmed and validated under
    // MTL_DEBUG_LAYER=1 with zero impact on the window swapchain.
    frame_buffer_t scratchScene = RenderGPUDevice_CreateFrameBuffer(
        64u, 64u, TextureGPUFormat::TextureGPUFormat_RGBA16F, true);
    SDL_GPUTexture *scratchOut =
        CreateRenderTarget2D(device, 128u, 128u, RenderGPUDevice_GetSwapchainFormat());
    SDL_GPUTexture *scratchOutDS = nullptr;
    {
        SDL_GPUTextureCreateInfo dsInfo = {};
        dsInfo.type = SDL_GPU_TEXTURETYPE_2D;
        dsInfo.format = RenderGPUDevice_GetDepthStencilFormat();
        dsInfo.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
        dsInfo.width = 128u;
        dsInfo.height = 128u;
        dsInfo.layer_count_or_depth = 1;
        dsInfo.num_levels = 1;
        dsInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;
        scratchOutDS = SDL_CreateGPUTexture(device, &dsInfo);
    }

    bool selfTestOk = false;
    if (scratchScene.handle != RENDER_FRAMEBUFFER_INVALID && scratchOut != nullptr &&
        scratchOutDS != nullptr)
    {
        HD2DGpuPipelines_ResetFrameStaging();

        HD2DGpuSceneContext warmCtx = {};
        warmCtx.frameDesc.viewportX = 0;
        warmCtx.frameDesc.viewportY = 0;
        warmCtx.frameDesc.viewportWidth = 64;
        warmCtx.frameDesc.viewportHeight = 64;
        warmCtx.frameDesc.windowWidth = 128;
        warmCtx.frameDesc.windowHeight = 128;
        warmCtx.frameDesc.sceneScale = 1.0f;
        warmCtx.frameDesc.visualPreset = HD2D_VISUAL_PRESET_DIORAMA;
        warmCtx.frameDesc.pixelScale = 2.0f;
        warmCtx.dofEnabled = true;
        warmCtx.dofIntensity = 50;
        warmCtx.effectiveVisualViewRange = 24;
        warmCtx.upscaleFilter = HD2D_UPSCALE_SHARP_BILINEAR;
        warmCtx.reflectionsEnabled = true;
        HD2DGpuPipelines_SetSceneContext(warmCtx);

        // Seed 1 minimal vertex triangle for each dynamic Pass 1b / Light / Particle pipeline
        ComputePass1bOrthoZO(0, 0, 64, 64, 1.0f, -1024, 1024, 0.0f, 0.0f, s_hd2d.pass1bProj.uProjection);
        s_hd2d.pass1bStaged = true;

        HD2DWaterVertex wv[3] = {};
        wv[0].pos[0] = 8.f;  wv[0].pos[1] = 8.f;  wv[0].params[3] = 1.f;
        wv[1].pos[0] = 56.f; wv[1].pos[1] = 8.f;  wv[1].params[3] = 1.f;
        wv[2].pos[0] = 32.f; wv[2].pos[1] = 56.f; wv[2].params[3] = 1.f;
        s_hd2d.waterVertCount = 3u;
        s_hd2d.waterByteOffset = AppendStagedBytes(wv, sizeof(wv));
        s_hd2d.reflectVertCount = 3u;
        s_hd2d.reflectByteOffset = AppendStagedBytes(wv, sizeof(wv));
        s_hd2d.waterUniforms = {};
        s_hd2d.waterUniforms.uSunDir[2] = 1.0f;
        s_hd2d.waterUniforms.uFresnelParams[2] = 1.48f;

        HD2DTelegraphVertex tv[3] = {};
        tv[0].pos[0] = 8.f;  tv[0].pos[1] = 8.f;  tv[0].centerRad[2] = 2.f; tv[0].angleArc[0] = 1.f;
        tv[1].pos[0] = 56.f; tv[1].pos[1] = 8.f;  tv[1].centerRad[2] = 2.f; tv[1].angleArc[0] = 1.f;
        tv[2].pos[0] = 32.f; tv[2].pos[1] = 56.f; tv[2].centerRad[2] = 2.f; tv[2].angleArc[0] = 1.f;
        s_hd2d.telegraphVertCount = 3u;
        s_hd2d.telegraphByteOffset = AppendStagedBytes(tv, sizeof(tv));
        s_hd2d.telegraphUniforms = { 0, 0.5f, 1, 0 };

        HD2DShadowVertex sv[3] = {};
        sv[0].pos[0] = 8.f;  sv[0].pos[1] = 8.f;  sv[0].params[3] = 0.4f;
        sv[1].pos[0] = 56.f; sv[1].pos[1] = 8.f;  sv[1].params[3] = 0.4f;
        sv[2].pos[0] = 32.f; sv[2].pos[1] = 56.f; sv[2].params[3] = 0.4f;
        s_hd2d.shadowDirVertCount = 3u;
        s_hd2d.shadowDirByteOffset = AppendStagedBytes(sv, sizeof(sv));
        s_hd2d.shadowAoVertCount = 3u;
        s_hd2d.shadowAoByteOffset = AppendStagedBytes(sv, sizeof(sv));

        HD2DLightQuadVertex lv[3] = {};
        lv[0] = { { -0.5f,  0.5f }, { -1.f, -1.f }, { 1.8f, 1.1f, 0.4f, 2.5f } };
        lv[1] = { {  0.5f,  0.5f }, {  1.f, -1.f }, { 1.8f, 1.1f, 0.4f, 2.5f } };
        lv[2] = { {  0.0f, -0.5f }, {  0.f,  1.f }, { 1.8f, 1.1f, 0.4f, 2.5f } };
        s_hd2d.lightPassStaged = true;
        s_hd2d.lightAmbient = { 0.4f, 0.42f, 0.48f };
        s_hd2d.lightVertCount = 3u;
        s_hd2d.lightByteOffset = AppendStagedBytes(lv, sizeof(lv));

        hd2d_particle_vertex_t pv[6] = {};
        pv[0] = { { -0.2f,  0.2f }, { -1.f, -1.f }, { 0.8f, 0.9f, 1.0f, 0.5f }, { 2.f, 0.3f } };
        pv[1] = { {  0.2f,  0.2f }, {  1.f, -1.f }, { 0.8f, 0.9f, 1.0f, 0.5f }, { 2.f, 0.3f } };
        pv[2] = { {  0.0f, -0.2f }, {  0.f,  1.f }, { 0.8f, 0.9f, 1.0f, 0.5f }, { 2.f, 0.3f } };
        pv[3] = { { -0.2f,  0.2f }, { -1.f, -1.f }, { 2.2f, 1.2f, 0.3f, 1.0f }, { 4.f, 0.3f } };
        pv[4] = { {  0.2f,  0.2f }, {  1.f, -1.f }, { 2.2f, 1.2f, 0.3f, 1.0f }, { 4.f, 0.3f } };
        pv[5] = { {  0.0f, -0.2f }, {  0.f,  1.f }, { 2.2f, 1.2f, 0.3f, 1.0f }, { 4.f, 0.3f } };
        s_hd2d.particlesStaged = true;
        s_hd2d.particleAlphaCount = 3u;
        s_hd2d.particleAddCount = 3u;
        s_hd2d.particleByteOffset = AppendStagedBytes(pv, sizeof(pv));

        SDL_GPUCommandBuffer *cmdBuf = SDL_AcquireGPUCommandBuffer(device);
        if (cmdBuf != nullptr)
        {
            SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmdBuf);
            if (cp != nullptr)
            {
                RenderGPUDevice_FlushPendingCopies(cp);
                HD2DGpuPipelines_UploadStagedVertices(cp);
                SDL_EndGPUCopyPass(cp);
            }

            // Clear scratch HDR Scene FBO
            RenderGPUFramebufferInfo fbInfo = {};
            if (RenderGPUDevice_GetFramebufferInfo(scratchScene.handle, &fbInfo))
            {
                SDL_GPUColorTargetInfo ct = {};
                ct.texture = fbInfo.colorTexture;
                ct.load_op = SDL_GPU_LOADOP_CLEAR;
                ct.store_op = SDL_GPU_STOREOP_STORE;
                ct.clear_color = { 0.7f, 0.5f, 0.3f, 1.0f };
                SDL_GPUDepthStencilTargetInfo ds = {};
                ds.texture = fbInfo.depthStencilTexture;
                ds.load_op = SDL_GPU_LOADOP_CLEAR;
                ds.store_op = SDL_GPU_STOREOP_STORE;
                ds.stencil_load_op = SDL_GPU_LOADOP_CLEAR;
                ds.stencil_store_op = SDL_GPU_STOREOP_STORE;
                ds.clear_depth = 1.0f;
                ds.clear_stencil = 0;
                SDL_GPURenderPass *clr = SDL_BeginGPURenderPass(cmdBuf, &ct, 1, &ds);
                if (clr != nullptr)
                {
                    SDL_EndGPURenderPass(clr);
                }
            }

            HD2DGpuPipelines_ExecutePass1b(cmdBuf, scratchScene.handle);
            HD2DGpuPipelines_ExecuteLightPass(cmdBuf);
            HD2DGpuPipelines_ExecuteParticles(cmdBuf, scratchScene.handle);

            // Warm up all 3 upscalers + Diorama + Gothic + Ghost 1:1 passthrough
            HD2DGpuPipelines_ExecutePostAndComposite(
                cmdBuf, scratchScene.handle, scratchOut, scratchOutDS, 128u, 128u, warmCtx);
            warmCtx.frameDesc.visualPreset = HD2D_VISUAL_PRESET_GOTHIC_CHIAROSCURO;
            warmCtx.upscaleFilter = HD2D_UPSCALE_MMPX;
            HD2DGpuPipelines_ExecutePostAndComposite(
                cmdBuf, scratchScene.handle, scratchOut, scratchOutDS, 128u, 128u, warmCtx);
            warmCtx.upscaleFilter = HD2D_UPSCALE_NEAREST;
            HD2DGpuPipelines_ExecutePostAndComposite(
                cmdBuf, scratchScene.handle, scratchOut, scratchOutDS, 128u, 128u, warmCtx);
            warmCtx.frameDesc.pixelScale = 1.0f;
            warmCtx.frameDesc.ghostTint = true;
            HD2DGpuPipelines_ExecutePostAndComposite(
                cmdBuf, scratchScene.handle, scratchOut, scratchOutDS, 128u, 128u, warmCtx);

            // Exercise ALL Phase 6 Tier B stages (World + MotionVectors + Shadows + 100k Particles
            // + FroxelFog + DeferredPBR + Pure-SDL_GPU Compute FSR 1.0 Pre-AA/EASU/RCAS + Background
            // Blit + LDR Swapchain FSR 1.0) ONLY when RendererTier==2 (0 MB when RendererTier != 2).
            bool warmedTierBWorld = false;
            bool warmTierBFullOk = false;
            uint64_t warmTierBPeakBytes = 0ull;
            uint64_t warmTierBAfterReleaseBytes = 0ull;
            if (HD2DGpuPipelines_GetActiveRendererTier() == kDioramaRendererTierB_Diorama)
            {
                DioramaChunkInput warmChunk;
                warmChunk.key = { 0u, 0, 0 };
                warmChunk.maxDrawZ = 127;
                warmChunk.noDrawRoof = false;
                for (int lx = 0; lx < kDioramaChunkTiles; ++lx)
                {
                    for (int ly = 0; ly < kDioramaChunkTiles; ++ly)
                    {
                        DioramaLandCell &c = warmChunk.land[lx][ly];
                        c.tileId = (lx == 7) ? 0x00A8u : 0x0003u; // Grass + water edge
                        c.tileFlags = (lx == 7) ? kDioramaTileFlag_Wet : 0ull;
                        c.z = (lx < 4) ? 0 : 8; // Steep cliff terrace in middle
                        c.zX1 = (lx + 1 < 4) ? 0 : 8;
                        c.zY1 = c.z;
                        c.zX1Y1 = c.zX1;
                    }
                }
                DioramaStaticInstance wallInst;
                wallInst.localX = 2u;
                wallInst.localY = 2u;
                wallInst.z = 0;
                wallInst.graphic = 0x0025u;
                wallInst.tileFlags = kDioramaTileFlag_Wall;
                wallInst.height = 20u;
                warmChunk.statics.push_back(wallInst);

                DioramaStaticInstance doorInst;
                doorInst.localX = 3u;
                doorInst.localY = 2u;
                doorInst.z = 0;
                doorInst.graphic = 0x0675u;
                doorInst.tileFlags = kDioramaTileFlag_Door;
                doorInst.height = 20u;
                warmChunk.statics.push_back(doorInst);

                DioramaStaticInstance brazierInst;
                brazierInst.localX = 4u;
                brazierInst.localY = 4u;
                brazierInst.z = 8;
                brazierInst.graphic = 0x0E31u;
                brazierInst.tileFlags = kDioramaTileFlag_LightSource;
                brazierInst.height = 8u;
                warmChunk.statics.push_back(brazierInst);

                s_hd2d.dioramaWorldPass.BeginVisibleChunkSet(0u, 127, false);
                s_hd2d.dioramaWorldPass.SubmitChunk(warmChunk);
                s_hd2d.dioramaWorldPass.EndVisibleChunkSet();

                // Seed 64 FireballEmbers particles + localized PBR spell point light for warm-up.
                s_hd2d.gpuParticles.EmitPreset(
                    GpuParticlePreset::FireballEmbers, 32.0f, 32.0f, 16.0f, 64u, true);

                DioramaOrthoCameraState warmCam;
                warmCam.viewportWidth = 64;
                warmCam.viewportHeight = 64;
                warmCam.rendererTier = kDioramaRendererTierB_Diorama;
                const bool tbFrame1 = HD2DGpuPipelines_ExecuteTierBPasses(
                    cmdBuf, 64u, 64u, warmCam, nullptr, nullptr);

                // Exercise continuous pan + stepping mobile FloatOffset stamp + temporal fog on frame 2.
                warmCam.worldOriginPxX = 8.0f;
                warmCam.worldOriginPxY = 4.0f;
                DioramaMobileMotionInput warmMob;
                warmMob.minU = 0.25f;
                warmMob.minV = 0.25f;
                warmMob.maxU = 0.75f;
                warmMob.maxV = 0.75f;
                warmMob.currFloatOffsetPxX = 2.0f;
                s_hd2d.motionPass.AddMobileMotion(warmMob);
                const bool tbFrame2 = HD2DGpuPipelines_ExecuteTierBPasses(
                    cmdBuf, 64u, 64u, warmCam, nullptr, nullptr);

                // Exercise 2x HDR FSR 1.0 Pre-AA + EASU + Conservative RCAS upscale (64x64 -> 128x128)
                // on the lit Tier B diorama output, then restore 1:1 64x64 before ExecutePass1b blit.
                if (s_hd2d.tierBHdrUpscaler && s_hd2d.tierBLitColorTex != nullptr)
                {
                    UpscalerDispatchDesc warm2x;
                    warm2x.inputColor = s_hd2d.tierBLitColorTex;
                    warm2x.inputWidth = 64u;
                    warm2x.inputHeight = 64u;
                    warm2x.outputWidth = 128u;
                    warm2x.outputHeight = 128u;
                    warm2x.sharpness = kFsr1DefaultRcasSharpness;
                    warm2x.enablePreEasuAA = true;
                    warm2x.enableRcas = true;
                    warm2x.inputIsHdrLinear = true;
                    warm2x.unJitteredPostUpscaleSprites = true;
                    if (s_hd2d.tierBHdrUpscaler->Execute(device, cmdBuf, warm2x) &&
                        s_hd2d.tierBHdrUpscaler->GetOutputTexture() != nullptr)
                    {
                        s_hd2d.tierBActiveCompositeTex =
                            s_hd2d.tierBHdrUpscaler->GetOutputTexture();
                    }
                }

                // Exercise depth-tested Tier B background composite with 2D lightmap compensation
                // behind upright sprites + post-composite swapchain output.
                s_hd2d.lightmapExecutedThisFrame = false;
                HD2DGpuPipelines_ExecutePass1b(cmdBuf, scratchScene.handle);
                warmCtx.frameDesc.pixelScale = 2.0f;
                warmCtx.frameDesc.ghostTint = false;
                warmCtx.frameDesc.visualPreset = HD2D_VISUAL_PRESET_DIORAMA;
                HD2DGpuPipelines_ExecutePostAndComposite(
                    cmdBuf, scratchScene.handle, scratchOut, scratchOutDS, 128u, 128u, warmCtx);

                warmTierBPeakBytes = HD2DGpuPipelines_GetTierBTotalVramBytes();
                warmTierBFullOk = tbFrame1 && tbFrame2;
                warmedTierBWorld = true;
            }

            selfTestOk = SDL_SubmitGPUCommandBuffer(cmdBuf);
            SDL_WaitForGPUIdle(device);
            if (warmedTierBWorld)
            {
                HD2DGpuPipelines_ReleaseTierBResources();
                warmTierBAfterReleaseBytes = HD2DGpuPipelines_GetTierBTotalVramBytes();

                // Verify worst-case 4K Tier B unified-memory budget (ADR-006 §3 #4 <= 2.0 GB).
                const uint64_t worstShadowFroxel =
                    ShadowMapPass_ComputeVramBytes(true) +
                    FroxelVolumetricFog_ComputeVramBytes(2560u, 1440u, true) +
                    DioramaAoGi_ComputeVramBytes(2560u, 1440u, true);
                const uint64_t worstUpscaler =
                    UpscalerFSR_ComputeVramBytes(2560u, 1440u, 3840u, 2160u, 8u, true, true) +
                    (40ull * 1000ull * 1000ull); // Swapchain + ImGui overhead
                const TierBVramBreakdown vram4k = Upscaler_ComputeTierBVramBreakdown(
                    kTierBDownsizedHdArtBytes,
                    kDioramaChunkCacheMaxBudgetBytes,
                    kDioramaGBuffer1440pBytes,
                    worstShadowFroxel,
                    GpuParticle_ComputeActiveVramBytes() + (90ull * 1000ull * 1000ull),
                    worstUpscaler);
                const UpscalerResolutionResult upStatus =
                    HD2DGpuPipelines_GetEffectiveUpscalerStatus();
                Info(
                    Renderer,
                    "MOD-043 Tier B warm-up: fullStagesOk=%d peakWarmBytes=%llu (%.2f MB) "
                    "postReleaseBytes=%llu upscaler=%s(fallback=%d) "
                    "budget4KTotal=%.2f MB <= 2000 MB (pass=%d)",
                    warmTierBFullOk ? 1 : 0,
                    static_cast<unsigned long long>(warmTierBPeakBytes),
                    double(warmTierBPeakBytes) / (1000.0 * 1000.0),
                    static_cast<unsigned long long>(warmTierBAfterReleaseBytes),
                    upStatus.effectiveName,
                    upStatus.fellBack ? 1 : 0,
                    double(vram4k.totalBytes) / (1000.0 * 1000.0),
                    vram4k.within2GbBudget ? 1 : 0);
            }
        }

        HD2DGpuPipelines_ResetFrameStaging();
        s_hd2d.lastCompositeSrcW = 0u;
        s_hd2d.lastCompositeSrcH = 0u;
        s_hd2d.lastCompositeDstW = 0u;
        s_hd2d.lastCompositeDstH = 0u;
        s_hd2d.lastCompositeUpscalerLabel = nullptr;
        s_hd2d.lastLoggedTierBUpscalerMode = -1;
        s_hd2d.lastLoggedTierBUpscalerLabel = nullptr;
        RenderGPUDevice_ClearActiveFrameState();
    }

    if (scratchOutDS != nullptr)
    {
        SDL_ReleaseGPUTexture(device, scratchOutDS);
    }
    if (scratchOut != nullptr)
    {
        SDL_ReleaseGPUTexture(device, scratchOut);
    }
    if (scratchScene.handle != RENDER_FRAMEBUFFER_INVALID)
    {
        RenderGPUDevice_DestroyFrameBuffer(scratchScene);
    }

    s_hd2d.warmedUp = true;
    Info(
        Renderer,
        "MOD-030 HD2DGpuPipelines warm-up: selfTest=%d pass1b=1 lightPass=1 particles=1 dof=1 "
        "bloomMips=%d tonemap=1 upscale3=1 swapchainFmt=%d",
        selfTestOk ? 1 : 0,
        s_hd2d.bloomMipCount,
        int(s_hd2d.cachedSwapchainFormat));
}

SDL_GPUShader *HD2DGpuPipelines_GetWorldVertexShader()
{
    return s_hd2d.vsWorld;
}

SDL_GPUShader *HD2DGpuPipelines_GetWorldFragmentShader()
{
    return s_hd2d.fsWorld;
}

SDL_GPUTexture *HD2DGpuPipelines_GetLightmapTexture()
{
    return s_hd2d.lightmapTex;
}

SDL_GPUTexture *HD2DGpuPipelines_GetBloomMipTexture(int level)
{
    if (level < 0 || level >= s_hd2d.bloomMipCount)
    {
        return nullptr;
    }
    return s_hd2d.bloomMips[level].texture;
}

void HD2DGpuPipelines_ResetFrameStaging()
{
    s_hd2d.stagedBytes.clear();
    s_hd2d.hasSceneCtx = false;
    s_hd2d.pass1bStaged = false;
    s_hd2d.pass1bCamFracX = 0.0f;
    s_hd2d.pass1bCamFracY = 0.0f;
    s_hd2d.waterVertCount = 0u;
    s_hd2d.reflectVertCount = 0u;
    s_hd2d.telegraphVertCount = 0u;
    s_hd2d.shadowDirVertCount = 0u;
    s_hd2d.shadowAoVertCount = 0u;
    s_hd2d.lightPassStaged = false;
    s_hd2d.lightmapExecutedThisFrame = false;
    s_hd2d.lightVertCount = 0u;
    s_hd2d.particlesStaged = false;
    s_hd2d.particleAlphaCount = 0u;
    s_hd2d.particleAddCount = 0u;
}

void HD2DGpuPipelines_SetSceneContext(const HD2DGpuSceneContext &ctx)
{
    s_hd2d.sceneCtx = ctx;
    s_hd2d.hasSceneCtx = true;
    s_hd2d.lastKnownTicksMs = ctx.ticksMs;

    if (s_hd2d.telegraphLastMapIndex >= 0 && int(ctx.mapIndex) != s_hd2d.telegraphLastMapIndex)
    {
        HD2DTelegraphs_ClearStore(&s_hd2d.telegraphStore);
    }
    s_hd2d.telegraphLastMapIndex = int(ctx.mapIndex);
}

void HD2DGpuPipelines_StagePass1b(float camFracX, float camFracY)
{
    if (!s_hd2d.initialized || !s_hd2d.hasSceneCtx)
    {
        return;
    }

    const HD2DGpuSceneContext &sc = s_hd2d.sceneCtx;
    const HD2DFrameDesc &desc = sc.frameDesc;
    if (desc.visualPreset == 0 || desc.viewportWidth <= 0 || desc.viewportHeight <= 0)
    {
        return;
    }

    s_hd2d.pass1bStaged = true;
    s_hd2d.pass1bCamFracX = camFracX;
    s_hd2d.pass1bCamFracY = camFracY;
    ComputePass1bOrthoZO(
        desc.viewportX,
        desc.viewportY,
        desc.viewportWidth,
        desc.viewportHeight,
        desc.sceneScale,
        desc.cameraNearZ,
        desc.cameraFarZ,
        camFracX,
        camFracY,
        s_hd2d.pass1bProj.uProjection);

    size_t casterCount = 0;
    const HD2DShadowCaster *casters = HD2DPassHost_GetShadowCasters(&casterCount);
    const float timeSeconds = float(sc.ticksMs) * 0.001f;

    // 1. MOD-012 Animated Water & Reflections
    if (HD2DWater_GetTileCount() > 0u)
    {
        HD2DWaterContext wCtx;
        wCtx.visualPreset = desc.visualPreset;
        wCtx.serverHour = sc.serverHour;
        wCtx.serverMinute = sc.serverMinute;
        wCtx.lightLevel = sc.lightLevel;
        wCtx.personalLightLevel = sc.personalLightLevel;
        wCtx.mapIndex = sc.mapIndex;
        wCtx.playerX = sc.playerX;
        wCtx.playerY = sc.playerY;
        wCtx.windowDrawOffsetX = sc.windowDrawOffsetX;
        wCtx.windowDrawOffsetY = sc.windowDrawOffsetY;
        wCtx.worldDepthRef = desc.worldDepthRef;
        wCtx.viewportX = desc.viewportX;
        wCtx.viewportY = desc.viewportY;
        wCtx.viewportWidth = desc.viewportWidth;
        wCtx.viewportHeight = desc.viewportHeight;
        wCtx.sceneScale = (desc.sceneScale != 0.0f) ? desc.sceneScale : 1.0f;
        wCtx.timeSeconds = timeSeconds;
        wCtx.reflectionsEnabled = sc.reflectionsEnabled;

        const HD2DWaterVisualParams visParams = HD2DWater_ComputeVisualParams(wCtx);

        HD2DWaterPointLight allLights[HD2D_MAX_POINT_LIGHTS];
        HD2DWaterPointLight selectedLights[HD2D_MAX_WATER_LIGHTS];
        size_t selectedLightCount = 0u;
        if (wCtx.reflectionsEnabled)
        {
            size_t rawLightCount = 0;
            const HD2DPointLight *rawLights = HD2DLighting_GetLights(&rawLightCount);
            if (rawLights != nullptr && rawLightCount > 0u)
            {
                const size_t n = std::min(rawLightCount, size_t(HD2D_MAX_POINT_LIGHTS));
                for (size_t i = 0; i < n; ++i)
                {
                    const HD2DPointLight &lt = rawLights[i];
                    allLights[i].worldX = float(lt.worldX) + 0.5f;
                    allLights[i].worldY = float(lt.worldY) + 0.5f;
                    allLights[i].radiusTiles = ClampF(lt.radius / 38.0f, 1.5f, 10.0f);
                    allLights[i].intensity = ClampF(lt.intensity, 0.25f, 2.2f);
                    allLights[i].r = lt.r;
                    allLights[i].g = lt.g;
                    allLights[i].b = lt.b;
                    allLights[i].flicker = HD2DLighting_ComputeFlickerMultiplier(
                        lt.flickerPhase, lt.flickerAmp, lt.flickerSpeed, sc.ticksMs);
                }
                selectedLightCount = HD2DWater_SelectNearbyLights(
                    allLights, n, wCtx, selectedLights, HD2D_MAX_WATER_LIGHTS);
            }
        }

        s_hd2d.waterVerts.resize(HD2D_MAX_WATER_VERTICES);
        s_hd2d.reflectVerts.resize(HD2D_MAX_WATER_REFLECTION_VERTICES);
        const HD2DWaterBatchCounts wCounts = HD2DWater_BuildBatches(
            wCtx,
            visParams,
            &HD2DPassHost_FindPass1aSurface,
            casters,
            casterCount,
            s_hd2d.waterVerts.data(),
            s_hd2d.waterVerts.size(),
            s_hd2d.reflectVerts.data(),
            s_hd2d.reflectVerts.size());

        s_hd2d.waterVertCount = uint32_t(wCounts.waterVertices);
        s_hd2d.reflectVertCount = uint32_t(wCounts.reflectionVertices);
        if (s_hd2d.waterVertCount > 0u)
        {
            s_hd2d.waterByteOffset = AppendStagedBytes(
                s_hd2d.waterVerts.data(),
                s_hd2d.waterVertCount * uint32_t(sizeof(HD2DWaterVertex)));
        }
        if (s_hd2d.reflectVertCount > 0u)
        {
            s_hd2d.reflectByteOffset = AppendStagedBytes(
                s_hd2d.reflectVerts.data(),
                s_hd2d.reflectVertCount * uint32_t(sizeof(HD2DWaterVertex)));
        }

        WaterFragUniforms &wu = s_hd2d.waterUniforms;
        memset(&wu, 0, sizeof(wu));
        wu.uPassMode = 0;
        wu.uTime = timeSeconds;
        wu.uPointLightCount = int32_t(selectedLightCount);
        wu.uSunDir[0] = visParams.sunDir[0];
        wu.uSunDir[1] = visParams.sunDir[1];
        wu.uSunDir[2] = visParams.sunDir[2];
        wu.uSunGlintColor[0] = visParams.sunGlintColor[0];
        wu.uSunGlintColor[1] = visParams.sunGlintColor[1];
        wu.uSunGlintColor[2] = visParams.sunGlintColor[2];
        wu.uSunGlintColor[3] = visParams.sunGlintIntensity;
        wu.uWaveTint[0] = visParams.waveTint[0];
        wu.uWaveTint[1] = visParams.waveTint[1];
        wu.uWaveTint[2] = visParams.waveTint[2];
        wu.uWaveTint[3] = visParams.waveOpacity;
        wu.uFoamColor[0] = visParams.foamColor[0];
        wu.uFoamColor[1] = visParams.foamColor[1];
        wu.uFoamColor[2] = visParams.foamColor[2];
        wu.uFoamColor[3] = visParams.foamIntensity;
        wu.uFresnelParams[0] = visParams.fresnelBias;
        wu.uFresnelParams[1] = visParams.fresnelScale;
        wu.uFresnelParams[2] = visParams.hdrGlintCap;
        for (size_t i = 0; i < selectedLightCount && i < HD2D_MAX_WATER_LIGHTS; ++i)
        {
            wu.uPointLightPosRad[i][0] = selectedLights[i].worldX;
            wu.uPointLightPosRad[i][1] = selectedLights[i].worldY;
            wu.uPointLightPosRad[i][2] = selectedLights[i].radiusTiles;
            wu.uPointLightPosRad[i][3] = selectedLights[i].intensity * selectedLights[i].flicker;
            wu.uPointLightColor[i][0] = selectedLights[i].r;
            wu.uPointLightColor[i][1] = selectedLights[i].g;
            wu.uPointLightColor[i][2] = selectedLights[i].b;
            wu.uPointLightColor[i][3] = 1.0f;
        }
    }

    // 2. MOD-024 Pass 1b Ground Telegraphs (all 4 SDFs)
    HD2DTelegraphs_TickStore(&s_hd2d.telegraphStore, sc.ticksMs);
    if (s_hd2d.telegraphStore.count > 0u)
    {
        HD2DTelegraphContext tCtx;
        tCtx.visualPreset = desc.visualPreset;
        tCtx.windowDrawOffsetX = sc.windowDrawOffsetX;
        tCtx.windowDrawOffsetY = sc.windowDrawOffsetY;
        tCtx.worldDepthRef = desc.worldDepthRef;
        tCtx.viewportX = desc.viewportX;
        tCtx.viewportY = desc.viewportY;
        tCtx.viewportWidth = desc.viewportWidth;
        tCtx.viewportHeight = desc.viewportHeight;
        tCtx.sceneScale = (desc.sceneScale != 0.0f) ? desc.sceneScale : 1.0f;
        tCtx.nowTicksMs = sc.ticksMs;
        tCtx.timeSeconds = timeSeconds;

        s_hd2d.telegraphVerts.resize(HD2D_MAX_TELEGRAPH_VERTICES);
        const HD2DTelegraphBatchCounts tCounts = HD2DTelegraphs_BuildBatch(
            s_hd2d.telegraphStore,
            tCtx,
            &HD2DPassHost_FindPass1aSurface,
            s_hd2d.telegraphVerts.data(),
            s_hd2d.telegraphVerts.size());

        s_hd2d.telegraphVertCount = uint32_t(tCounts.vertices);
        if (s_hd2d.telegraphVertCount > 0u)
        {
            s_hd2d.telegraphByteOffset = AppendStagedBytes(
                s_hd2d.telegraphVerts.data(),
                s_hd2d.telegraphVertCount * uint32_t(sizeof(HD2DTelegraphVertex)));
            s_hd2d.telegraphUniforms.uPassMode = 0;
            s_hd2d.telegraphUniforms.uTime = timeSeconds;
            s_hd2d.telegraphUniforms.uPreset = desc.visualPreset;
            s_hd2d.telegraphUniforms._pad0 = 0;
        }
    }

    // 3. MOD-010 Stencil-Once Directional Shadows & Contact AO
    if (casters != nullptr && casterCount > 0u)
    {
        HD2DShadowContext shCtx;
        shCtx.visualPreset = desc.visualPreset;
        shCtx.serverHour = sc.serverHour;
        shCtx.serverMinute = sc.serverMinute;
        shCtx.lightLevel = sc.lightLevel;
        shCtx.personalLightLevel = sc.personalLightLevel;
        shCtx.mapIndex = sc.mapIndex;
        shCtx.playerX = sc.playerX;
        shCtx.playerY = sc.playerY;
        shCtx.windowDrawOffsetX = sc.windowDrawOffsetX;
        shCtx.windowDrawOffsetY = sc.windowDrawOffsetY;
        shCtx.worldDepthRef = desc.worldDepthRef;
        shCtx.viewportX = desc.viewportX;
        shCtx.viewportY = desc.viewportY;
        shCtx.viewportWidth = desc.viewportWidth;
        shCtx.viewportHeight = desc.viewportHeight;
        shCtx.sceneScale = (desc.sceneScale != 0.0f) ? desc.sceneScale : 1.0f;
        shCtx.tierBActive =
            (HD2DGpuPipelines_GetActiveRendererTier() == kDioramaRendererTierB_Diorama);

        const HD2DSunAndRimState sunState = HD2DShadows_ComputeSunAndRim(shCtx);
        s_hd2d.shadowDirVerts.resize(HD2D_MAX_SHADOW_VERTICES);
        s_hd2d.shadowAoVerts.resize(HD2D_MAX_SHADOW_VERTICES);
        const HD2DShadowBatchCounts shCounts = HD2DShadows_BuildBatches(
            casters,
            casterCount,
            shCtx,
            sunState,
            &HD2DPassHost_FindPass1aSurface,
            sc.staticCasterFilter,
            s_hd2d.shadowDirVerts.data(),
            s_hd2d.shadowDirVerts.size(),
            s_hd2d.shadowAoVerts.data(),
            s_hd2d.shadowAoVerts.size());

        s_hd2d.shadowDirVertCount = uint32_t(shCounts.directionalVertices);
        s_hd2d.shadowAoVertCount = uint32_t(shCounts.contactAoVertices);
        if (s_hd2d.shadowDirVertCount > 0u)
        {
            s_hd2d.shadowDirByteOffset = AppendStagedBytes(
                s_hd2d.shadowDirVerts.data(),
                s_hd2d.shadowDirVertCount * uint32_t(sizeof(HD2DShadowVertex)));
        }
        if (s_hd2d.shadowAoVertCount > 0u)
        {
            s_hd2d.shadowAoByteOffset = AppendStagedBytes(
                s_hd2d.shadowAoVerts.data(),
                s_hd2d.shadowAoVertCount * uint32_t(sizeof(HD2DShadowVertex)));
        }
    }
}

void HD2DGpuPipelines_StageLightPass()
{
    if (!s_hd2d.initialized || !s_hd2d.hasSceneCtx)
    {
        return;
    }

    const HD2DGpuSceneContext &sc = s_hd2d.sceneCtx;
    const HD2DFrameDesc &desc = sc.frameDesc;
    if (desc.visualPreset == 0 || desc.viewportWidth <= 0 || desc.viewportHeight <= 0)
    {
        return;
    }

    // Live Tier B gameplay shades sceneFb via Stage 6 DeferredPbrLighting (hasLightmap = false),
    // so skip staging & drawing the unused half-res 2D lightmap (keep active for warm-up, Tier A,
    // and ghost/death fallback).
    if (s_hd2d.warmedUp && !desc.ghostTint && !desc.deathScreen &&
        HD2DGpuPipelines_GetActiveRendererTier() == kDioramaRendererTierB_Diorama &&
        s_hd2d.tierBPrePassesReady && s_hd2d.deferredPbr.IsReady() &&
        s_hd2d.tierBLitColorTex != nullptr)
    {
        return;
    }

    HD2DLightingContext lCtx;
    lCtx.viewportX = desc.viewportX;
    lCtx.viewportY = desc.viewportY;
    lCtx.viewportWidth = desc.viewportWidth;
    lCtx.viewportHeight = desc.viewportHeight;
    lCtx.sceneScale = (desc.sceneScale != 0.0f) ? desc.sceneScale : 1.0f;
    lCtx.visualPreset = desc.visualPreset;
    lCtx.lightLevel = sc.lightLevel;
    lCtx.personalLightLevel = sc.personalLightLevel;
    lCtx.mapIndex = sc.mapIndex;
    lCtx.darkNights = sc.darkNights;
    lCtx.ticksMs = sc.ticksMs;
    lCtx.playerX = sc.playerX;
    lCtx.playerY = sc.playerY;
    lCtx.windowDrawOffsetX = sc.windowDrawOffsetX;
    lCtx.windowDrawOffsetY = sc.windowDrawOffsetY;

    s_hd2d.lightPassStaged = true;
    s_hd2d.lightAmbient = HD2DLighting_ComputeAmbient(lCtx);

    size_t lightCount = 0;
    const HD2DPointLight *lights = HD2DLighting_GetLights(&lightCount);
    if (lights != nullptr && lightCount > 0u)
    {
        const HD2DOrthoBounds bounds = HD2DLighting_ComputeOrthoBounds(
            desc.viewportX, desc.viewportY, desc.viewportWidth, desc.viewportHeight, lCtx.sceneScale);
        s_hd2d.lightVerts.resize(size_t(HD2D_MAX_POINT_LIGHTS) * 6u);
        size_t visible = 0;
        const size_t vertCount = HD2DLighting_BuildBatchedQuadVertices(
            lights,
            lightCount,
            bounds,
            sc.ticksMs,
            s_hd2d.lightVerts.data(),
            s_hd2d.lightVerts.size(),
            &visible);
        s_hd2d.lightVertCount = uint32_t(vertCount);
        if (s_hd2d.lightVertCount > 0u)
        {
            s_hd2d.lightByteOffset = AppendStagedBytes(
                s_hd2d.lightVerts.data(),
                s_hd2d.lightVertCount * uint32_t(sizeof(HD2DLightQuadVertex)));
        }
    }
}

void HD2DGpuPipelines_StageParticles()
{
    if (!s_hd2d.initialized || !s_hd2d.hasSceneCtx)
    {
        return;
    }

    const HD2DFrameDesc &desc = s_hd2d.sceneCtx.frameDesc;
    if (desc.ghostTint || desc.deathScreen || desc.viewportWidth <= 0 || desc.viewportHeight <= 0)
    {
        return;
    }

    const hd2d_particle_pool_t *pool = hd2d_particles_global_pool();
    if (pool == nullptr || pool->count == 0u)
    {
        return;
    }

    const hd2d_particle_ortho_t ortho = hd2d_particles_compute_ortho(
        float(desc.viewportX),
        float(desc.viewportY),
        float(desc.viewportWidth),
        float(desc.viewportHeight),
        (desc.sceneScale != 0.0f) ? desc.sceneScale : 1.0f);

    s_hd2d.particleVerts.resize(HD2D_PARTICLES_MAX_VERTICES);
    hd2d_particle_batch_counts_t counts = {};
    const size_t total = hd2d_particles_build_vertices(
        pool, &ortho, s_hd2d.particleVerts.data(), s_hd2d.particleVerts.size(), &counts);
    if (total == 0u)
    {
        return;
    }

    s_hd2d.particlesStaged = true;
    s_hd2d.particleAlphaCount = counts.alpha_vertices;
    s_hd2d.particleAddCount = counts.additive_vertices;
    s_hd2d.particleByteOffset = AppendStagedBytes(
        s_hd2d.particleVerts.data(), uint32_t(total * sizeof(hd2d_particle_vertex_t)));
}

bool HD2DGpuPipelines_HasStagedVertices()
{
    const bool hasTierBCopies =
        (HD2DGpuPipelines_GetActiveRendererTier() == kDioramaRendererTierB_Diorama) &&
        (s_hd2d.dioramaWorldPass.HasPendingGpuUploads() ||
         (s_hd2d.gpuParticles.IsAllocated() && s_hd2d.gpuParticles.GetPendingSpawnCount() > 0u) ||
         (s_hd2d.froxelFog.IsAllocated() && s_hd2d.froxelFog.HasPendingLightUpload()) ||
         (s_hd2d.deferredPbr.IsReady() && s_hd2d.deferredPbr.HasPendingLightUpload()));
    return !s_hd2d.stagedBytes.empty() || hasTierBCopies;
}

void HD2DGpuPipelines_UploadStagedVertices(SDL_GPUCopyPass *copyPass)
{
    if (!s_hd2d.initialized || copyPass == nullptr)
    {
        return;
    }

    SDL_GPUDevice *device = RenderGPUDevice_GetDevice();
    if (device == nullptr)
    {
        return;
    }

    // Strict Copy-Before-Render hoisting for all Phase 6 Tier B GPU buffers.
    if (HD2DGpuPipelines_GetActiveRendererTier() == kDioramaRendererTierB_Diorama)
    {
        if (s_hd2d.dioramaWorldPass.HasPendingGpuUploads())
        {
            s_hd2d.dioramaWorldPass.UploadDirtyChunks(device, copyPass);
        }
        if (s_hd2d.gpuParticles.IsAllocated() && s_hd2d.gpuParticles.GetPendingSpawnCount() > 0u)
        {
            s_hd2d.gpuParticles.UploadPendingSpawns(copyPass);
        }
        if (s_hd2d.froxelFog.IsAllocated() && s_hd2d.froxelFog.HasPendingLightUpload())
        {
            s_hd2d.froxelFog.UploadStagedPointLights(device, copyPass);
        }
        if (s_hd2d.deferredPbr.IsReady() && s_hd2d.deferredPbr.HasPendingLightUpload())
        {
            s_hd2d.deferredPbr.UploadStagedPointLights(device, copyPass);
        }
    }

    if (s_hd2d.stagedBytes.empty())
    {
        return;
    }

    const uint32_t byteSize = uint32_t(s_hd2d.stagedBytes.size());
    if (!s_hd2d.dynamicRing.EnsureCapacity(device, byteSize))
    {
        return;
    }

    void *mapped = SDL_MapGPUTransferBuffer(device, s_hd2d.dynamicRing.transferBuffer, true);
    if (mapped == nullptr)
    {
        return;
    }
    memcpy(mapped, s_hd2d.stagedBytes.data(), byteSize);
    SDL_UnmapGPUTransferBuffer(device, s_hd2d.dynamicRing.transferBuffer);

    SDL_GPUTransferBufferLocation srcLoc = {};
    srcLoc.transfer_buffer = s_hd2d.dynamicRing.transferBuffer;
    srcLoc.offset = 0;

    SDL_GPUBufferRegion dstReg = {};
    dstReg.buffer = s_hd2d.dynamicRing.gpuBuffer;
    dstReg.offset = 0;
    dstReg.size = byteSize;

    SDL_UploadToGPUBuffer(copyPass, &srcLoc, &dstReg, true);
}

void HD2DGpuPipelines_ExecutePass1b(SDL_GPUCommandBuffer *cmdBuf, framebuffer_handle_t sceneFb)
{
    if (!s_hd2d.initialized || !s_hd2d.pass1bStaged || cmdBuf == nullptr)
    {
        return;
    }

    RenderGPUFramebufferInfo fbInfo = {};
    if (!RenderGPUDevice_GetFramebufferInfo(sceneFb, &fbInfo) || fbInfo.colorTexture == nullptr ||
        fbInfo.depthStencilTexture == nullptr)
    {
        return;
    }

    const SDL_GPUViewport fullVp = { 0.0f, 0.0f, float(fbInfo.width), float(fbInfo.height), 0.0f, 1.0f };
    const SDL_Rect fullScissor = { 0, 0, int(fbInfo.width), int(fbInfo.height) };

    // Composite the pre-EASU-AA'd, FSR 1.0 upscaled Tier B 3D PBR diorama behind the
    // un-jittered output-resolution upright 2D/HD sprites in sceneFb (ADR-006 §2.3 / RSK-12).
    // Major #2 fix: ExecuteLightPass only consumes already-staged lightVerts/lightAmbient,
    // so run it once beforehand and pre-compensate Tier B HDR radiance against uLightmapTex
    // in RGBA16F so fs_dof_lit_haze's `lin *= lm` restores exact 1:1 PBR diorama brightness
    // while Pass 1a & Pass 1c upright 2D sprites receive normal 1x 2D lightmap lighting!
    // Standalone warm-up background blit validation only (!s_hd2d.warmedUp).
    // During live Tier B gameplay, real textured UO terrain/walls stay in sceneFb and Stage 6
    // DeferredPbrLighting shades sceneFb cleanly at the start of ExecutePostAndComposite.
    if (!s_hd2d.warmedUp && s_hd2d.tierBDeferredCompositeActive &&
        s_hd2d.tierBOutputReadyThisFrame && s_hd2d.tierBActiveCompositeTex != nullptr &&
        s_hd2d.pipTierBBlit != nullptr)
    {
        if (s_hd2d.lightPassStaged && !s_hd2d.lightmapExecutedThisFrame)
        {
            HD2DGpuPipelines_ExecuteLightPass(cmdBuf);
        }

        SDL_GPUSampler *linearSampler = RenderGPUDevice_GetLinearSampler();
        SDL_GPUTexture *whiteTex = RenderGPUDevice_GetWhiteTexture2D();
        if (linearSampler != nullptr && whiteTex != nullptr)
        {
            const bool hasLm = s_hd2d.lightmapExecutedThisFrame && (s_hd2d.lightmapTex != nullptr);
            SDL_GPUColorTargetInfo ct = {};
            ct.texture = fbInfo.colorTexture;
            ct.load_op = SDL_GPU_LOADOP_LOAD;
            ct.store_op = SDL_GPU_STOREOP_STORE;

            SDL_GPUDepthStencilTargetInfo ds = {};
            ds.texture = fbInfo.depthStencilTexture;
            ds.load_op = SDL_GPU_LOADOP_LOAD;
            ds.store_op = SDL_GPU_STOREOP_STORE;
            ds.stencil_load_op = SDL_GPU_LOADOP_LOAD;
            ds.stencil_store_op = SDL_GPU_STOREOP_STORE;

            SDL_GPURenderPass *blitPass = SDL_BeginGPURenderPass(cmdBuf, &ct, 1u, &ds);
            if (blitPass != nullptr)
            {
                SDL_SetGPUViewport(blitPass, &fullVp);
                SDL_SetGPUScissor(blitPass, &fullScissor);
                SDL_BindGPUGraphicsPipeline(blitPass, s_hd2d.pipTierBBlit);
                const SDL_GPUTextureSamplerBinding blitBindings[2] = {
                    { s_hd2d.tierBActiveCompositeTex, linearSampler },
                    { hasLm ? s_hd2d.lightmapTex : whiteTex, linearSampler },
                };
                SDL_BindGPUFragmentSamplers(blitPass, 0u, blitBindings, 2u);
                TierBBlitUniforms blitU = {};
                blitU.uEncodeParams[0] = 1.0f; // Encode linear HDR -> gamma^(1/2.2) matching sceneFb
                blitU.uEncodeParams[1] = 1.0f;
                blitU.uEncodeParams[2] = hasLm ? 1.0f : 0.0f; // Inverse-compensate uLightmapTex
                SDL_PushGPUFragmentUniformData(cmdBuf, 0u, &blitU, uint32_t(sizeof(blitU)));
                SDL_DrawGPUPrimitives(blitPass, 3u, 1u, 0u, 0u);
                SDL_EndGPURenderPass(blitPass);
            }
        }
    }

    // Optional Tier B pre-world/Pass 1b hook seam (MOD-039..043) runs even on frames
    // with zero dynamic Pass 1b vertices.
    if (s_hd2d.tierBPreWorldHook != nullptr)
    {
        HD2DTierBFrameContext tbCtx = {};
        tbCtx.device = RenderGPUDevice_GetDevice();
        tbCtx.cmdBuf = cmdBuf;
        tbCtx.sceneColor = fbInfo.colorTexture;
        tbCtx.sceneDepthStencil = fbInfo.depthStencilTexture;
        tbCtx.lightmap = s_hd2d.lightmapTex;
        tbCtx.sceneWidth = fbInfo.width;
        tbCtx.sceneHeight = fbInfo.height;
        tbCtx.frameDesc = &s_hd2d.sceneCtx.frameDesc;
        tbCtx.gbuffer = &s_hd2d.dioramaGBuffer;
        tbCtx.motionPass = &s_hd2d.motionPass;
        tbCtx.worldPass = &s_hd2d.dioramaWorldPass;
        tbCtx.shadowPass = &s_hd2d.shadowMapPass;
        tbCtx.froxelFog = &s_hd2d.froxelFog;
        tbCtx.deferredPbr = &s_hd2d.deferredPbr;
        tbCtx.particleCompute = &s_hd2d.gpuParticles;
        tbCtx.upscaler = s_hd2d.tierBHdrUpscaler.get();
        tbCtx.litDioramaColor = s_hd2d.tierBActiveCompositeTex;
        tbCtx.rendererTier = HD2DGpuPipelines_GetActiveRendererTier();
        tbCtx.upscalerMode = HD2DGpuPipelines_GetActiveUpscalerMode();
        tbCtx.historyResetFlags = s_hd2d.motionPass.GetHistoryResetFlags();
        s_hd2d.tierBPreWorldHook(tbCtx, s_hd2d.tierBPreWorldUserData);
    }

    if (s_hd2d.dynamicRing.gpuBuffer == nullptr)
    {
        return;
    }

    // Pass 1b-A: Water (writes stencil=1) + Reflections (tests stencil==1) + Ground Telegraphs
    if (s_hd2d.waterVertCount > 0u || s_hd2d.telegraphVertCount > 0u)
    {
        SDL_GPUColorTargetInfo colorTarget = {};
        colorTarget.texture = fbInfo.colorTexture;
        colorTarget.load_op = SDL_GPU_LOADOP_LOAD;
        colorTarget.store_op = SDL_GPU_STOREOP_STORE;

        SDL_GPUDepthStencilTargetInfo dsTarget = {};
        dsTarget.texture = fbInfo.depthStencilTexture;
        dsTarget.load_op = SDL_GPU_LOADOP_LOAD;
        dsTarget.store_op = SDL_GPU_STOREOP_STORE;
        dsTarget.stencil_load_op = SDL_GPU_LOADOP_CLEAR;
        dsTarget.stencil_store_op = SDL_GPU_STOREOP_STORE;
        dsTarget.clear_stencil = 0;

        SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmdBuf, &colorTarget, 1, &dsTarget);
        if (pass != nullptr)
        {
            SDL_SetGPUViewport(pass, &fullVp);
            SDL_SetGPUScissor(pass, &fullScissor);
            SDL_PushGPUVertexUniformData(cmdBuf, 0, &s_hd2d.pass1bProj, sizeof(s_hd2d.pass1bProj));

            if (s_hd2d.waterVertCount > 0u)
            {
                SDL_BindGPUGraphicsPipeline(pass, s_hd2d.pipWater);
                SDL_SetGPUStencilReference(pass, 1u);
                SDL_GPUBufferBinding vb = { s_hd2d.dynamicRing.gpuBuffer, s_hd2d.waterByteOffset };
                SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
                s_hd2d.waterUniforms.uPassMode = 0;
                SDL_PushGPUFragmentUniformData(
                    cmdBuf, 0, &s_hd2d.waterUniforms, sizeof(s_hd2d.waterUniforms));
                SDL_DrawGPUPrimitives(pass, s_hd2d.waterVertCount, 1, 0, 0);

                if (s_hd2d.reflectVertCount > 0u)
                {
                    SDL_BindGPUGraphicsPipeline(pass, s_hd2d.pipWaterReflect);
                    SDL_SetGPUStencilReference(pass, 1u);
                    SDL_GPUBufferBinding rvb = { s_hd2d.dynamicRing.gpuBuffer,
                                                 s_hd2d.reflectByteOffset };
                    SDL_BindGPUVertexBuffers(pass, 0, &rvb, 1);
                    s_hd2d.waterUniforms.uPassMode = 1;
                    SDL_PushGPUFragmentUniformData(
                        cmdBuf, 0, &s_hd2d.waterUniforms, sizeof(s_hd2d.waterUniforms));
                    SDL_DrawGPUPrimitives(pass, s_hd2d.reflectVertCount, 1, 0, 0);
                }
            }

            if (s_hd2d.telegraphVertCount > 0u)
            {
                SDL_BindGPUGraphicsPipeline(pass, s_hd2d.pipTelegraph);
                SDL_GPUBufferBinding tvb = { s_hd2d.dynamicRing.gpuBuffer,
                                             s_hd2d.telegraphByteOffset };
                SDL_BindGPUVertexBuffers(pass, 0, &tvb, 1);
                SDL_PushGPUFragmentUniformData(
                    cmdBuf, 0, &s_hd2d.telegraphUniforms, sizeof(s_hd2d.telegraphUniforms));
                SDL_DrawGPUPrimitives(pass, s_hd2d.telegraphVertCount, 1, 0, 0);
            }

            SDL_EndGPURenderPass(pass);
        }
    }

    // Pass 1b-B: Stencil-Once Directional Shadows (stencil==0 -> INCR) + Contact AO
    if (s_hd2d.shadowDirVertCount > 0u || s_hd2d.shadowAoVertCount > 0u)
    {
        SDL_GPUColorTargetInfo colorTarget = {};
        colorTarget.texture = fbInfo.colorTexture;
        colorTarget.load_op = SDL_GPU_LOADOP_LOAD;
        colorTarget.store_op = SDL_GPU_STOREOP_STORE;

        SDL_GPUDepthStencilTargetInfo dsTarget = {};
        dsTarget.texture = fbInfo.depthStencilTexture;
        dsTarget.load_op = SDL_GPU_LOADOP_LOAD;
        dsTarget.store_op = SDL_GPU_STOREOP_STORE;
        dsTarget.stencil_load_op = SDL_GPU_LOADOP_CLEAR;
        dsTarget.stencil_store_op = SDL_GPU_STOREOP_STORE;
        dsTarget.clear_stencil = 0;

        SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmdBuf, &colorTarget, 1, &dsTarget);
        if (pass != nullptr)
        {
            SDL_SetGPUViewport(pass, &fullVp);
            SDL_SetGPUScissor(pass, &fullScissor);
            SDL_PushGPUVertexUniformData(cmdBuf, 0, &s_hd2d.pass1bProj, sizeof(s_hd2d.pass1bProj));

            if (s_hd2d.shadowDirVertCount > 0u)
            {
                SDL_BindGPUGraphicsPipeline(pass, s_hd2d.pipShadowDir);
                SDL_SetGPUStencilReference(pass, 0u);
                SDL_GPUBufferBinding svb = { s_hd2d.dynamicRing.gpuBuffer,
                                             s_hd2d.shadowDirByteOffset };
                SDL_BindGPUVertexBuffers(pass, 0, &svb, 1);
                ShadowFragUniforms su = { 0, 0, 0, 0 };
                SDL_PushGPUFragmentUniformData(cmdBuf, 0, &su, sizeof(su));
                SDL_DrawGPUPrimitives(pass, s_hd2d.shadowDirVertCount, 1, 0, 0);
            }

            if (s_hd2d.shadowAoVertCount > 0u)
            {
                SDL_BindGPUGraphicsPipeline(pass, s_hd2d.pipShadowAo);
                SDL_GPUBufferBinding avb = { s_hd2d.dynamicRing.gpuBuffer,
                                             s_hd2d.shadowAoByteOffset };
                SDL_BindGPUVertexBuffers(pass, 0, &avb, 1);
                ShadowFragUniforms su = { 1, 0, 0, 0 };
                SDL_PushGPUFragmentUniformData(cmdBuf, 0, &su, sizeof(su));
                SDL_DrawGPUPrimitives(pass, s_hd2d.shadowAoVertCount, 1, 0, 0);
            }

            SDL_EndGPURenderPass(pass);
        }
    }
}

void HD2DGpuPipelines_ExecuteLightPass(SDL_GPUCommandBuffer *cmdBuf)
{
    if (!s_hd2d.initialized || !s_hd2d.lightPassStaged || s_hd2d.lightmapExecutedThisFrame ||
        cmdBuf == nullptr || s_hd2d.lightmapTex == nullptr)
    {
        return;
    }

    if (s_hd2d.warmedUp && s_hd2d.hasSceneCtx &&
        !s_hd2d.sceneCtx.frameDesc.ghostTint && !s_hd2d.sceneCtx.frameDesc.deathScreen &&
        HD2DGpuPipelines_GetActiveRendererTier() == kDioramaRendererTierB_Diorama &&
        s_hd2d.tierBPrePassesReady && s_hd2d.deferredPbr.IsReady() &&
        s_hd2d.tierBLitColorTex != nullptr)
    {
        return;
    }

    SDL_GPUColorTargetInfo colorTarget = {};
    colorTarget.texture = s_hd2d.lightmapTex;
    colorTarget.load_op = SDL_GPU_LOADOP_CLEAR;
    colorTarget.store_op = SDL_GPU_STOREOP_STORE;
    colorTarget.clear_color = { s_hd2d.lightAmbient.r,
                                s_hd2d.lightAmbient.g,
                                s_hd2d.lightAmbient.b,
                                1.0f };

    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmdBuf, &colorTarget, 1, nullptr);
    if (pass == nullptr)
    {
        return;
    }

    if (s_hd2d.lightVertCount > 0u && s_hd2d.dynamicRing.gpuBuffer != nullptr)
    {
        const SDL_GPUViewport vp = {
            0.0f, 0.0f, float(s_hd2d.lightmapW), float(s_hd2d.lightmapH), 0.0f, 1.0f
        };
        const SDL_Rect sc = { 0, 0, int(s_hd2d.lightmapW), int(s_hd2d.lightmapH) };
        SDL_BindGPUGraphicsPipeline(pass, s_hd2d.pipLight);
        SDL_SetGPUViewport(pass, &vp);
        SDL_SetGPUScissor(pass, &sc);

        SDL_GPUBufferBinding vb = { s_hd2d.dynamicRing.gpuBuffer, s_hd2d.lightByteOffset };
        SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
        SDL_DrawGPUPrimitives(pass, s_hd2d.lightVertCount, 1, 0, 0);
    }

    SDL_EndGPURenderPass(pass);
    s_hd2d.lightmapExecutedThisFrame = true;
}

void HD2DGpuPipelines_ExecuteParticles(SDL_GPUCommandBuffer *cmdBuf, framebuffer_handle_t sceneFb)
{
    if (!s_hd2d.initialized || !s_hd2d.particlesStaged || cmdBuf == nullptr ||
        s_hd2d.dynamicRing.gpuBuffer == nullptr ||
        (s_hd2d.particleAlphaCount == 0u && s_hd2d.particleAddCount == 0u))
    {
        return;
    }

    RenderGPUFramebufferInfo fbInfo = {};
    if (!RenderGPUDevice_GetFramebufferInfo(sceneFb, &fbInfo) || fbInfo.colorTexture == nullptr ||
        fbInfo.depthStencilTexture == nullptr)
    {
        return;
    }

    SDL_GPUColorTargetInfo colorTarget = {};
    colorTarget.texture = fbInfo.colorTexture;
    colorTarget.load_op = SDL_GPU_LOADOP_LOAD;
    colorTarget.store_op = SDL_GPU_STOREOP_STORE;

    SDL_GPUDepthStencilTargetInfo dsTarget = {};
    dsTarget.texture = fbInfo.depthStencilTexture;
    dsTarget.load_op = SDL_GPU_LOADOP_LOAD;
    dsTarget.store_op = SDL_GPU_STOREOP_STORE;
    dsTarget.stencil_load_op = SDL_GPU_LOADOP_LOAD;
    dsTarget.stencil_store_op = SDL_GPU_STOREOP_STORE;

    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmdBuf, &colorTarget, 1, &dsTarget);
    if (pass == nullptr)
    {
        return;
    }

    const SDL_GPUViewport vp = { 0.0f, 0.0f, float(fbInfo.width), float(fbInfo.height), 0.0f, 1.0f };
    const SDL_Rect sc = { 0, 0, int(fbInfo.width), int(fbInfo.height) };
    SDL_SetGPUViewport(pass, &vp);
    SDL_SetGPUScissor(pass, &sc);

    SDL_GPUBufferBinding vb = { s_hd2d.dynamicRing.gpuBuffer, s_hd2d.particleByteOffset };
    SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);

    if (s_hd2d.particleAlphaCount > 0u)
    {
        SDL_BindGPUGraphicsPipeline(pass, s_hd2d.pipParticleAlpha);
        SDL_DrawGPUPrimitives(pass, s_hd2d.particleAlphaCount, 1, 0, 0);
    }
    if (s_hd2d.particleAddCount > 0u)
    {
        SDL_BindGPUGraphicsPipeline(pass, s_hd2d.pipParticleAdd);
        SDL_DrawGPUPrimitives(pass, s_hd2d.particleAddCount, 1, s_hd2d.particleAlphaCount, 0);
    }

    SDL_EndGPURenderPass(pass);
}

void HD2DGpuPipelines_ExecutePostAndComposite(
    SDL_GPUCommandBuffer *cmdBuf,
    framebuffer_handle_t sceneFb,
    SDL_GPUTexture *swapchainTex,
    SDL_GPUTexture *swapchainDS,
    uint32_t swapchainW,
    uint32_t swapchainH,
    const HD2DGpuSceneContext &ctx)
{
    if (!s_hd2d.initialized || cmdBuf == nullptr || swapchainTex == nullptr || swapchainW == 0u ||
        swapchainH == 0u)
    {
        return;
    }

    RenderGPUFramebufferInfo fbInfo = {};
    if (!RenderGPUDevice_GetFramebufferInfo(sceneFb, &fbInfo) || fbInfo.colorTexture == nullptr)
    {
        return;
    }

    if (!HD2DGpuPipelines_EnsureTargets(fbInfo.width, fbInfo.height))
    {
        return;
    }

    SDL_GPUSampler *linearSampler = RenderGPUDevice_GetLinearSampler();
    SDL_GPUSampler *nearestSampler = RenderGPUDevice_GetNearestSampler();
    SDL_GPUTexture *whiteTex = RenderGPUDevice_GetWhiteTexture2D();
    if (linearSampler == nullptr || nearestSampler == nullptr || whiteTex == nullptr)
    {
        return;
    }

    const HD2DFrameDesc &desc = ctx.frameDesc;
    const uint32_t sceneW = fbInfo.width;
    const uint32_t sceneH = fbInfo.height;
    const bool ghostOrDeath = desc.ghostTint || desc.deathScreen;
    const float ghostAmount = desc.ghostTint ? 0.90f : (desc.deathScreen ? 0.75f : 0.0f);

    bool hasLightmap = s_hd2d.lightmapExecutedThisFrame && (s_hd2d.lightmapTex != nullptr);
    SDL_GPUTexture *lmTex = hasLightmap ? s_hd2d.lightmapTex : whiteTex;
    bool isLinearLit = false;
    bool tierBPbrLit = false;
    SDL_GPUTexture *postInputTex = fbInfo.colorTexture;

    // -----------------------------------------------------------------------
    // 0. Tier B Stage 6 + Stage 7: Deferred Cook-Torrance GGX PBR Lighting
    //    (3D G-Buffer Normals/ORM/Depth + 2048^2 Sun & Torch Shadows + Froxel
    //    Volumetric Fog + Merged Torches/Spell Lights) over the REAL textured
    //    UO sceneFb, followed by depth-tested 3D GPU particles!
    // -----------------------------------------------------------------------
    if (s_hd2d.warmedUp && !ghostOrDeath &&
        HD2DGpuPipelines_GetActiveRendererTier() == kDioramaRendererTierB_Diorama &&
        s_hd2d.tierBPrePassesReady && s_hd2d.deferredPbr.IsReady() &&
        s_hd2d.tierBLitColorTex != nullptr && s_hd2d.tierBLitW == sceneW &&
        s_hd2d.tierBLitH == sceneH)
    {
        SDL_GPUDevice *tbDevice = RenderGPUDevice_GetDevice();
        bool aoGiOk = false;
        if (tbDevice != nullptr && s_hd2d.dioramaAoGi.IsReady() &&
            s_hd2d.dioramaAoGi.IsAllocated())
        {
            DioramaAoGiSettings aoGiCfg;
            // Slightly gentler AO in Gothic preset where ambient is already dark;
            // vibrant bounce + crisp corner occlusion in sunlit Diorama preset.
            if (desc.visualPreset == HD2D_VISUAL_PRESET_GOTHIC_CHIAROSCURO)
            {
                aoGiCfg.aoStrength = 0.72f;
                aoGiCfg.giStrength = 0.85f;
            }
            aoGiOk = s_hd2d.dioramaAoGi.Execute(
                tbDevice,
                cmdBuf,
                s_hd2d.dioramaGBuffer,
                fbInfo.colorTexture,
                s_hd2d.tierBFrameCam,
                s_hd2d.tierBWorldDepthRef,
                aoGiCfg);
        }
        if (tbDevice != nullptr &&
            s_hd2d.deferredPbr.Execute(
                tbDevice,
                cmdBuf,
                s_hd2d.dioramaGBuffer,
                s_hd2d.tierBShadowsOk ? &s_hd2d.shadowMapPass : nullptr,
                s_hd2d.tierBFroxelOk ? &s_hd2d.froxelFog : nullptr,
                s_hd2d.tierBFrameCam,
                s_hd2d.tierBFramePbrCfg,
                s_hd2d.tierBLitColorTex,
                sceneW,
                sceneH,
                fbInfo.colorTexture,
                aoGiOk ? &s_hd2d.dioramaAoGi : nullptr,
                s_hd2d.tierBWorldDepthRef))
        {
            if (s_hd2d.tierBParticlesSimOk && s_hd2d.gpuParticles.IsAllocated() &&
                s_hd2d.dioramaGBuffer.GetDepth() != nullptr)
            {
                SDL_GPUColorTargetInfo pColor = {};
                pColor.texture = s_hd2d.tierBLitColorTex;
                pColor.load_op = SDL_GPU_LOADOP_LOAD;
                pColor.store_op = SDL_GPU_STOREOP_STORE;
                pColor.cycle = false;

                SDL_GPUDepthStencilTargetInfo pDepth =
                    s_hd2d.dioramaGBuffer.MakeDepthTarget(false);
                SDL_GPURenderPass *pPass = SDL_BeginGPURenderPass(cmdBuf, &pColor, 1u, &pDepth);
                if (pPass != nullptr)
                {
                    const SDL_GPUViewport pVp = { 0.0f, 0.0f, float(sceneW), float(sceneH), 0.0f,
                                                  1.0f };
                    const SDL_Rect pSc = { 0, 0, int(sceneW), int(sceneH) };
                    SDL_SetGPUViewport(pPass, &pVp);
                    SDL_SetGPUScissor(pPass, &pSc);
                    s_hd2d.gpuParticles.Render(
                        pPass, cmdBuf, s_hd2d.tierBFrameCam, sceneW, sceneH, nullptr, nullptr);
                    SDL_EndGPURenderPass(pPass);
                }
            }

            postInputTex = s_hd2d.tierBLitColorTex;
            isLinearLit = true;
            tierBPbrLit = true;
            hasLightmap = false;
            lmTex = whiteTex;
        }
    }

    // -----------------------------------------------------------------------
    // 1. MOD-011 + MOD-028: DoF / Atmospheric Depth Haze / Dynamic Horizon Fog
    // -----------------------------------------------------------------------
    {
        float orthoSpanX = float(desc.viewportWidth);
        float orthoSpanY = float(desc.viewportHeight);
        float focusU = 0.5f;
        float focusV = 0.5f;
        hd2d_dof_compute_ortho_view(
            float(desc.viewportX),
            float(desc.viewportY),
            float(desc.viewportWidth),
            float(desc.viewportHeight),
            (desc.sceneScale != 0.0f) ? desc.sceneScale : 1.0f,
            &orthoSpanX,
            &orthoSpanY,
            &focusU,
            &focusV);

        hd2d_dof_params_t dofParams = hd2d_dof_default_params(
            desc.visualPreset, ctx.dofEnabled ? 1 : 0, ctx.dofIntensity, ghostOrDeath ? 1 : 0);

        // MOD-028 dynamic horizon edge-fog range aligned to active VisualViewRange
        const int effTiles = ctx.effectiveVisualViewRange;
        const float fogEndTiles = float(
            (effTiles < MIN_VIEW_RANGE)
                ? MIN_VIEW_RANGE
                : ((effTiles > MAX_VISUAL_VIEW_RANGE) ? MAX_VISUAL_VIEW_RANGE : effTiles));
        dofParams.horizon_end_tiles = fogEndTiles;
        dofParams.horizon_start_tiles =
            (fogEndTiles > 4.5f) ? (fogEndTiles - 4.5f) : (fogEndTiles * 0.75f);
        dofParams.focus_y = focusV;
        dofParams.has_lightmap = hasLightmap ? 1 : 0;
        dofParams.scene_is_linear = isLinearLit ? 1 : 0;

        DofLitHazeUniforms dhU = {};
        dhU.uFlags[0] = hasLightmap ? 1.0f : 0.0f;
        dhU.uFlags[1] = isLinearLit ? 1.0f : 0.0f;
        dhU.uFlags[2] = dofParams.focus_y;
        dhU.uFlags[3] = dofParams.haze_strength;
        dhU.uViewportTiles[0] = orthoSpanX;
        dhU.uViewportTiles[1] = orthoSpanY;
        dhU.uViewportTiles[2] = dofParams.horizon_start_tiles;
        dhU.uViewportTiles[3] = dofParams.horizon_end_tiles;
        dhU.uMistParams[0] = dofParams.haze_color[0];
        dhU.uMistParams[1] = dofParams.haze_color[1];
        dhU.uMistParams[2] = dofParams.haze_color[2];
        dhU.uMistParams[3] = dofParams.horizon_fog_strength;
        dhU.uFocusCenter[0] = focusU;
        dhU.uFocusCenter[1] = focusV;

        const SDL_GPUTextureSamplerBinding dhSamplers[2] = {
            { postInputTex, linearSampler },
            { lmTex, linearSampler },
        };
        RunFullscreenPass(
            cmdBuf,
            s_hd2d.dofLitTex,
            nullptr,
            false,
            false,
            0,
            0,
            sceneW,
            sceneH,
            s_hd2d.pipDofLitHaze,
            dhSamplers,
            2,
            &dhU,
            sizeof(dhU));

        postInputTex = s_hd2d.dofLitTex;
        isLinearLit = true;
        hasLightmap = false;
        lmTex = whiteTex;

        if (dofParams.dof_intensity > 0.001f && !ghostOrDeath)
        {
            const float blurRadius =
                (dofParams.blur_radius > 0.1f) ? dofParams.blur_radius : 1.65f;
            const float stepX = blurRadius / float(s_hd2d.dofHalfW);
            const float stepY = blurRadius / float(s_hd2d.dofHalfH);

            // Horizontal separable blur (scene -> half-res dofBlurA)
            DofBlurUniforms blurH = {};
            blurH.uBlurStep[0] = stepX;
            blurH.uBlurStep[1] = 0.0f;
            const SDL_GPUTextureSamplerBinding hSamp = { s_hd2d.dofLitTex, linearSampler };
            RunFullscreenPass(
                cmdBuf,
                s_hd2d.dofBlurA,
                nullptr,
                false,
                false,
                0,
                0,
                s_hd2d.dofHalfW,
                s_hd2d.dofHalfH,
                s_hd2d.pipDofBlur,
                &hSamp,
                1,
                &blurH,
                sizeof(blurH));

            // Vertical separable blur (dofBlurA -> dofBlurB)
            DofBlurUniforms blurV = {};
            blurV.uBlurStep[0] = 0.0f;
            blurV.uBlurStep[1] = stepY;
            const SDL_GPUTextureSamplerBinding vSamp = { s_hd2d.dofBlurA, linearSampler };
            RunFullscreenPass(
                cmdBuf,
                s_hd2d.dofBlurB,
                nullptr,
                false,
                false,
                0,
                0,
                s_hd2d.dofHalfW,
                s_hd2d.dofHalfH,
                s_hd2d.pipDofBlur,
                &vSamp,
                1,
                &blurV,
                sizeof(blurV));

            // Combine sharp + blurred by play-plane CoC
            DofCombineUniforms combU = {};
            combU.uDofParams[0] = dofParams.focus_y;
            combU.uDofParams[1] = dofParams.focus_half_band;
            combU.uDofParams[2] = dofParams.focus_falloff_end;
            combU.uDofParams[3] = dofParams.dof_intensity;
            const SDL_GPUTextureSamplerBinding cSamplers[2] = {
                { s_hd2d.dofLitTex, linearSampler },
                { s_hd2d.dofBlurB, linearSampler },
            };
            RunFullscreenPass(
                cmdBuf,
                s_hd2d.dofOutTex,
                nullptr,
                false,
                false,
                0,
                0,
                sceneW,
                sceneH,
                s_hd2d.pipDofCombine,
                cSamplers,
                2,
                &combU,
                sizeof(combU));

            postInputTex = s_hd2d.dofOutTex;
        }
    }

    // -----------------------------------------------------------------------
    // 2. MOD-009: 5-Level Karis/Jimenez Downsample + 3x3 Tent Additive Upsample
    // -----------------------------------------------------------------------
    hd2d_tonemap_params_t tmParams = hd2d_tonemap_default_params(
        desc.visualPreset, ghostAmount, hasLightmap ? 1 : 0, ghostOrDeath ? 1 : 0);
    if (tierBPbrLit && !ghostOrDeath)
    {
        // Calibrate Tier B linear PBR exposure & Karis bloom threshold so sunlit highlights
        // sparkle cleanly, cool shadows stay legible, and ONLY genuine HDR emissives bloom.
        tmParams.bloom_threshold = 1.22f;
        tmParams.bloom_soft_knee = 0.22f;
        if (desc.visualPreset == HD2D_VISUAL_PRESET_GOTHIC_CHIAROSCURO)
        {
            tmParams.exposure = 0.86f;
            tmParams.bloom_intensity = 0.20f;
        }
        else
        {
            tmParams.exposure = 0.94f;
            tmParams.bloom_intensity = 0.24f;
        }
    }
    const bool runBloom = (!ghostOrDeath && tmParams.bloom_intensity > 0.0001f && s_hd2d.bloomMipCount > 0);
    SDL_GPUTexture *bloomTex = whiteTex;

    if (runBloom)
    {
        BloomPrefilterUniforms preU = {};
        preU.uTexelAndLinear[0] = 1.0f / float(sceneW);
        preU.uTexelAndLinear[1] = 1.0f / float(sceneH);
        preU.uTexelAndLinear[2] = isLinearLit ? 1.0f : 0.0f;
        preU.uPrefilterParams[0] = tmParams.bloom_threshold;
        preU.uPrefilterParams[1] = tmParams.bloom_soft_knee;
        preU.uPrefilterParams[2] = hasLightmap ? 1.0f : 0.0f;
        preU.uPrefilterParams[3] = tmParams.exposure;

        const SDL_GPUTextureSamplerBinding preSamplers[2] = {
            { postInputTex, linearSampler },
            { lmTex, linearSampler },
        };
        RunFullscreenPass(
            cmdBuf,
            s_hd2d.bloomMips[0].texture,
            nullptr,
            false,
            false,
            0,
            0,
            s_hd2d.bloomMips[0].width,
            s_hd2d.bloomMips[0].height,
            s_hd2d.pipBloomPrefilter,
            preSamplers,
            2,
            &preU,
            sizeof(preU));

        for (int i = 1; i < s_hd2d.bloomMipCount; ++i)
        {
            BloomStepUniforms dsU = {};
            dsU.uTexelAndRadius[0] = 1.0f / float(s_hd2d.bloomMips[i - 1].width);
            dsU.uTexelAndRadius[1] = 1.0f / float(s_hd2d.bloomMips[i - 1].height);
            dsU.uTexelAndRadius[2] = 1.0f;
            const SDL_GPUTextureSamplerBinding dsSamp = { s_hd2d.bloomMips[i - 1].texture,
                                                          linearSampler };
            RunFullscreenPass(
                cmdBuf,
                s_hd2d.bloomMips[i].texture,
                nullptr,
                false,
                false,
                0,
                0,
                s_hd2d.bloomMips[i].width,
                s_hd2d.bloomMips[i].height,
                s_hd2d.pipBloomDownsample,
                &dsSamp,
                1,
                &dsU,
                sizeof(dsU));
        }

        for (int i = s_hd2d.bloomMipCount - 1; i >= 1; --i)
        {
            BloomStepUniforms usU = {};
            usU.uTexelAndRadius[0] = 1.0f / float(s_hd2d.bloomMips[i].width);
            usU.uTexelAndRadius[1] = 1.0f / float(s_hd2d.bloomMips[i].height);
            usU.uTexelAndRadius[2] = tmParams.filter_radius;
            const SDL_GPUTextureSamplerBinding usSamp = { s_hd2d.bloomMips[i].texture,
                                                          linearSampler };
            RunFullscreenPass(
                cmdBuf,
                s_hd2d.bloomMips[i - 1].texture,
                nullptr,
                false,
                true, // LOADOP_LOAD + additive blend onto mip[i-1]
                0,
                0,
                s_hd2d.bloomMips[i - 1].width,
                s_hd2d.bloomMips[i - 1].height,
                s_hd2d.pipBloomUpsample,
                &usSamp,
                1,
                &usU,
                sizeof(usU));
        }

        bloomTex = s_hd2d.bloomMips[0].texture;
    }

    // -----------------------------------------------------------------------
    // 3. ACES Filmic Chiaroscuro Tonemap + MOD-014 Upscaling into Swapchain
    // -----------------------------------------------------------------------
    const float pixelScale = hd2d_pixel_scale_clamp(desc.pixelScale);
    int physDst[4] = { desc.viewportX, desc.viewportY, desc.viewportWidth, desc.viewportHeight };
    hd2d_pixel_scale_rect(
        desc.viewportX, desc.viewportY, desc.viewportWidth, desc.viewportHeight, pixelScale, physDst);

    // Clamp destination viewport strictly within swapchain bounds (Metal top-left origin)
    int dstX = std::max(0, physDst[0]);
    int dstY = std::max(0, physDst[1]);
    int dstW = std::max(0, physDst[2]);
    int dstH = std::max(0, physDst[3]);
    if (dstX + dstW > int(swapchainW))
    {
        dstW = int(swapchainW) - dstX;
    }
    if (dstY + dstH > int(swapchainH))
    {
        dstH = int(swapchainH) - dstY;
    }
    if (dstW <= 0 || dstH <= 0)
    {
        return;
    }

    TonemapCompositeUniforms tmU = {};
    tmU.uCompositeFlags[0] = hasLightmap ? 1.0f : 0.0f;
    tmU.uCompositeFlags[1] = runBloom ? tmParams.bloom_intensity : 0.0f;
    tmU.uCompositeFlags[2] = tmParams.ghost_strength;
    tmU.uCompositeFlags[3] = isLinearLit ? 1.0f : 0.0f;
    tmU.uGradeParams[0] = tmParams.exposure;
    tmU.uGradeParams[1] = tmParams.saturation;
    tmU.uGradeParams[2] = tmParams.vignette;
    tmU.uGradeParams[3] = float(tmParams.visual_preset);

    const SDL_GPUTextureSamplerBinding tmSamplers[3] = {
        { postInputTex, linearSampler },
        { lmTex, linearSampler },
        { bloomTex, linearSampler },
    };

    bool swColorCleared = false;
    bool swDepthCleared = false;
    bool swStencilCleared = false;
    RenderGPUDevice_GetSwapchainCleared(&swColorCleared, &swDepthCleared, &swStencilCleared);
    const bool clearSwapchainNow = !swColorCleared;

    const bool needsUpscale =
        !hd2d_upscale_is_passthrough(int(sceneW), int(sceneH), dstW, dstH) &&
        (s_hd2d.upscaleSrcTex != nullptr);

    s_hd2d.lastCompositeSrcW = sceneW;
    s_hd2d.lastCompositeSrcH = sceneH;
    s_hd2d.lastCompositeDstW = uint32_t(dstW);
    s_hd2d.lastCompositeDstH = uint32_t(dstH);

    const int activeTier = HD2DGpuPipelines_GetActiveRendererTier();
    const int activeUpMode = HD2DGpuPipelines_GetActiveUpscalerMode();
    const UpscalerResolutionResult upRes =
        ResolveEffectiveUpscaler(activeTier, activeUpMode, true);
    SDL_GPUDevice *device = RenderGPUDevice_GetDevice();

    if (needsUpscale)
    {
        // Tonemap into RGBA8 upscale source at logical scene resolution
        RunFullscreenPass(
            cmdBuf,
            s_hd2d.upscaleSrcTex,
            nullptr,
            false,
            false,
            0,
            0,
            sceneW,
            sceneH,
            s_hd2d.pipTonemapToLdr,
            tmSamplers,
            3,
            &tmU,
            sizeof(tmU));

        // Optional Phase 6 Tier B custom upscaler hook seam.
        bool handledByTierB = false;
        if (s_hd2d.tierBUpscalerHook != nullptr)
        {
            HD2DTierBFrameContext tbCtx = {};
            tbCtx.device = device;
            tbCtx.cmdBuf = cmdBuf;
            tbCtx.sceneColor = fbInfo.colorTexture;
            tbCtx.sceneDepthStencil = fbInfo.depthStencilTexture;
            tbCtx.lightmap = s_hd2d.lightmapTex;
            tbCtx.sceneWidth = sceneW;
            tbCtx.sceneHeight = sceneH;
            tbCtx.frameDesc = &desc;
            tbCtx.gbuffer = &s_hd2d.dioramaGBuffer;
            tbCtx.motionPass = &s_hd2d.motionPass;
            tbCtx.worldPass = &s_hd2d.dioramaWorldPass;
            tbCtx.shadowPass = &s_hd2d.shadowMapPass;
            tbCtx.froxelFog = &s_hd2d.froxelFog;
            tbCtx.deferredPbr = &s_hd2d.deferredPbr;
            tbCtx.particleCompute = &s_hd2d.gpuParticles;
            tbCtx.upscaler = s_hd2d.tierBHdrUpscaler.get();
            tbCtx.litDioramaColor = s_hd2d.tierBActiveCompositeTex;
            tbCtx.rendererTier = activeTier;
            tbCtx.upscalerMode = activeUpMode;
            tbCtx.historyResetFlags = s_hd2d.motionPass.GetHistoryResetFlags();
            handledByTierB = s_hd2d.tierBUpscalerHook(
                tbCtx,
                s_hd2d.upscaleSrcTex,
                sceneW,
                sceneH,
                swapchainTex,
                uint32_t(dstX),
                uint32_t(dstY),
                uint32_t(dstW),
                uint32_t(dstH),
                s_hd2d.tierBUpscalerUserData);
            if (handledByTierB)
            {
                s_hd2d.lastCompositeUpscalerLabel = "Tier B Custom Hook";
            }
        }

        // Built-in Tier B spatial Compute FSR 1.0 (Pre-EASU AA + 12-tap directional EASU +
        // conservative RCAS) when upscaling logical 1x scene -> physical HiDPI output (e.g. 2x Retina).
        if (!handledByTierB && activeTier == kDioramaRendererTierB_Diorama &&
            upRes.usesTierBComputeUpscaler && device != nullptr)
        {
            if (!s_hd2d.tierBPostFsrUpscaler)
            {
                s_hd2d.tierBPostFsrUpscaler = CreateUpscaler(UpscalerBackendKind::FSR1);
                if (s_hd2d.tierBPostFsrUpscaler)
                {
                    s_hd2d.tierBPostFsrUpscaler->Init(device);
                }
            }
            if (s_hd2d.tierBPostFsrUpscaler)
            {
                UpscalerDispatchDesc postFsrDesc;
                postFsrDesc.inputColor = s_hd2d.upscaleSrcTex;
                postFsrDesc.outputColor = nullptr;
                postFsrDesc.inputWidth = sceneW;
                postFsrDesc.inputHeight = sceneH;
                postFsrDesc.outputWidth = uint32_t(dstW);
                postFsrDesc.outputHeight = uint32_t(dstH);
                postFsrDesc.sharpness = kFsr1MaxConservativeRcasSharpness;
                postFsrDesc.enablePreEasuAA = true; // ADR-006 §3 #1 pre-EASU spatial AA
                postFsrDesc.enableRcas = true;
                postFsrDesc.inputIsHdrLinear = false;
                postFsrDesc.unJitteredPostUpscaleSprites = true;

                if (s_hd2d.tierBPostFsrUpscaler->Execute(device, cmdBuf, postFsrDesc) &&
                    s_hd2d.tierBPostFsrUpscaler->GetOutputTexture() != nullptr)
                {
                    UpscaleUniforms copyU = {};
                    copyU.uSrcAndEq[0] = float(dstW);
                    copyU.uSrcAndEq[1] = float(dstH);
                    copyU.uSrcAndEq[2] = 0.0f;
                    copyU.uDstRect[0] = float(dstX);
                    copyU.uDstRect[1] = float(dstY);
                    copyU.uDstRect[2] = float(dstW);
                    copyU.uDstRect[3] = float(dstH);

                    const SDL_GPUTextureSamplerBinding fsrBinding = {
                        s_hd2d.tierBPostFsrUpscaler->GetOutputTexture(),
                        nearestSampler,
                    };
                    RunFullscreenPass(
                        cmdBuf,
                        swapchainTex,
                        swapchainDS,
                        clearSwapchainNow,
                        !clearSwapchainNow,
                        uint32_t(dstX),
                        uint32_t(dstY),
                        uint32_t(dstW),
                        uint32_t(dstH),
                        s_hd2d.pipUpscaleNearest,
                        &fsrBinding,
                        1,
                        &copyU,
                        sizeof(copyU));
                    handledByTierB = true;
                    s_hd2d.lastCompositeUpscalerLabel = "FSR 1.0 (Pre-AA + EASU + RCAS)";
                }
            }
        }
        else if (s_hd2d.tierBPostFsrUpscaler &&
                 s_hd2d.tierBPostFsrUpscaler->GetAllocatedBytes() > 0ull && device != nullptr)
        {
            s_hd2d.tierBPostFsrUpscaler->ReleaseResources(device);
        }

        if (!handledByTierB)
        {
            int filter = hd2d_upscale_sanitize_filter(ctx.upscaleFilter);
            if (activeTier == kDioramaRendererTierB_Diorama)
            {
                if (activeUpMode == kUpscalerConfigMode_Off)
                {
                    filter = HD2D_UPSCALE_NEAREST;
                }
                else if (activeUpMode == kUpscalerConfigMode_MMpx)
                {
                    filter = HD2D_UPSCALE_MMPX;
                }
            }

            SDL_GPUGraphicsPipeline *upPip = s_hd2d.pipUpscaleSharpBilinear;
            SDL_GPUSampler *upSamp = linearSampler;
            s_hd2d.lastCompositeUpscalerLabel = "Sharp-Bilinear";
            if (filter == HD2D_UPSCALE_NEAREST)
            {
                upPip = s_hd2d.pipUpscaleNearest;
                upSamp = nearestSampler;
                s_hd2d.lastCompositeUpscalerLabel =
                    (activeTier == kDioramaRendererTierB_Diorama) ? "Off (Nearest 2x)" : "Classic (Nearest)";
            }
            else if (filter == HD2D_UPSCALE_MMPX)
            {
                upPip = s_hd2d.pipUpscaleMmpx;
                upSamp = nearestSampler;
                s_hd2d.lastCompositeUpscalerLabel = "MMpx (Pixel-Art Edge)";
            }

            UpscaleUniforms upU = {};
            upU.uSrcAndEq[0] = float(sceneW);
            upU.uSrcAndEq[1] = float(sceneH);
            // Perceptual sRGB tolerance (~11.5/255) so MMpx diagonal edge reconstruction fires
            // cleanly on shaded UO art + post-tonemap lighting/haze/vignette gradients.
            upU.uSrcAndEq[2] = 0.045f;
            upU.uDstRect[0] = float(dstX);
            upU.uDstRect[1] = float(dstY);
            upU.uDstRect[2] = float(dstW);
            upU.uDstRect[3] = float(dstH);

            const SDL_GPUTextureSamplerBinding upBinding = { s_hd2d.upscaleSrcTex, upSamp };
            RunFullscreenPass(
                cmdBuf,
                swapchainTex,
                swapchainDS,
                clearSwapchainNow,
                !clearSwapchainNow,
                uint32_t(dstX),
                uint32_t(dstY),
                uint32_t(dstW),
                uint32_t(dstH),
                upPip,
                &upBinding,
                1,
                &upU,
                sizeof(upU));
        }
    }
    else
    {
        bool handled1to1Fsr = false;
        if (activeTier == kDioramaRendererTierB_Diorama && upRes.usesTierBComputeUpscaler &&
            s_hd2d.upscaleSrcTex != nullptr && device != nullptr)
        {
            // Tonemap to RGBA8 at 1:1 logical resolution and apply FSR 1.0 Native AA + RCAS fast path.
            RunFullscreenPass(
                cmdBuf,
                s_hd2d.upscaleSrcTex,
                nullptr,
                false,
                false,
                0,
                0,
                sceneW,
                sceneH,
                s_hd2d.pipTonemapToLdr,
                tmSamplers,
                3,
                &tmU,
                sizeof(tmU));

            if (!s_hd2d.tierBPostFsrUpscaler)
            {
                s_hd2d.tierBPostFsrUpscaler = CreateUpscaler(UpscalerBackendKind::FSR1);
                if (s_hd2d.tierBPostFsrUpscaler)
                {
                    s_hd2d.tierBPostFsrUpscaler->Init(device);
                }
            }
            if (s_hd2d.tierBPostFsrUpscaler)
            {
                UpscalerDispatchDesc postFsrDesc;
                postFsrDesc.inputColor = s_hd2d.upscaleSrcTex;
                postFsrDesc.outputColor = nullptr;
                postFsrDesc.inputWidth = sceneW;
                postFsrDesc.inputHeight = sceneH;
                postFsrDesc.outputWidth = sceneW;
                postFsrDesc.outputHeight = sceneH;
                postFsrDesc.sharpness = kFsr1MaxConservativeRcasSharpness;
                postFsrDesc.enablePreEasuAA = true;
                postFsrDesc.enableRcas = true;
                postFsrDesc.inputIsHdrLinear = false;
                postFsrDesc.unJitteredPostUpscaleSprites = true;

                if (s_hd2d.tierBPostFsrUpscaler->Execute(device, cmdBuf, postFsrDesc) &&
                    s_hd2d.tierBPostFsrUpscaler->GetOutputTexture() != nullptr)
                {
                    UpscaleUniforms copyU = {};
                    copyU.uSrcAndEq[0] = float(sceneW);
                    copyU.uSrcAndEq[1] = float(sceneH);
                    copyU.uSrcAndEq[2] = 0.0f;
                    copyU.uDstRect[0] = float(dstX);
                    copyU.uDstRect[1] = float(dstY);
                    copyU.uDstRect[2] = float(dstW);
                    copyU.uDstRect[3] = float(dstH);

                    const SDL_GPUTextureSamplerBinding fsrBinding = {
                        s_hd2d.tierBPostFsrUpscaler->GetOutputTexture(),
                        nearestSampler,
                    };
                    RunFullscreenPass(
                        cmdBuf,
                        swapchainTex,
                        swapchainDS,
                        clearSwapchainNow,
                        !clearSwapchainNow,
                        uint32_t(dstX),
                        uint32_t(dstY),
                        uint32_t(dstW),
                        uint32_t(dstH),
                        s_hd2d.pipUpscaleNearest,
                        &fsrBinding,
                        1,
                        &copyU,
                        sizeof(copyU));
                    handled1to1Fsr = true;
                    s_hd2d.lastCompositeUpscalerLabel = "FSR 1.0 (Native AA + RCAS)";
                }
            }
        }

        if (!handled1to1Fsr)
        {
            if (s_hd2d.tierBPostFsrUpscaler &&
                s_hd2d.tierBPostFsrUpscaler->GetAllocatedBytes() > 0ull && device != nullptr)
            {
                s_hd2d.tierBPostFsrUpscaler->ReleaseResources(device);
            }
            s_hd2d.lastCompositeUpscalerLabel =
                (activeTier == kDioramaRendererTierB_Diorama &&
                 activeUpMode == kUpscalerConfigMode_Off)
                    ? "Off (1:1 Native)"
                    : "1:1 Native (No Upscale)";

            // 1:1 passthrough: tonemap directly into swapchain
            RunFullscreenPass(
                cmdBuf,
                swapchainTex,
                swapchainDS,
                clearSwapchainNow,
                !clearSwapchainNow,
                uint32_t(dstX),
                uint32_t(dstY),
                uint32_t(dstW),
                uint32_t(dstH),
                s_hd2d.pipTonemapToSwapchain,
                tmSamplers,
                3,
                &tmU,
                sizeof(tmU));
        }
    }

    if (s_hd2d.warmedUp && activeTier == kDioramaRendererTierB_Diorama &&
        (s_hd2d.lastLoggedTierBUpscalerMode != activeUpMode ||
         s_hd2d.lastLoggedTierBUpscalerLabel != s_hd2d.lastCompositeUpscalerLabel))
    {
        s_hd2d.lastLoggedTierBUpscalerMode = activeUpMode;
        s_hd2d.lastLoggedTierBUpscalerLabel = s_hd2d.lastCompositeUpscalerLabel;
        const uint64_t fsrBytes =
            (s_hd2d.tierBHdrUpscaler ? s_hd2d.tierBHdrUpscaler->GetAllocatedBytes() : 0ull) +
            (s_hd2d.tierBPostFsrUpscaler ? s_hd2d.tierBPostFsrUpscaler->GetAllocatedBytes() : 0ull);
        Info(
            Renderer,
            "MOD-043 Tier B Upscaler active: mode=%d (%s) pass=%s %ux%u->%ux%u fsrVram=%.2f MB",
            activeUpMode,
            upRes.effectiveName,
            s_hd2d.lastCompositeUpscalerLabel ? s_hd2d.lastCompositeUpscalerLabel : "unknown",
            sceneW,
            sceneH,
            uint32_t(dstW),
            uint32_t(dstH),
            double(fsrBytes) / (1000.0 * 1000.0));
    }

    if (clearSwapchainNow)
    {
        RenderGPUDevice_MarkSwapchainCleared(true, true, true);
    }
}
