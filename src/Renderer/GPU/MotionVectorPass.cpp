// SPDX-License-Identifier: AGPL-3.0-or-later

#include "MotionVectorPass.h"

#include <cmath>
#include <cstring>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/ext/matrix_clip_space.hpp>

#ifndef XUO_HEADLESS_UNIT_TEST
#include <common/logging/logging.h>
#if defined(XUO_DIORAMA_HAS_MOTION_METALLIB)
#include "diorama_motion_vectors_metal.h"
#endif
#endif

namespace {

// Must match MotionVectorUniforms in shaders/motion_vectors.metal byte-for-byte.
struct MotionVectorGpuUniforms
{
    float prevViewProjInvCurrViewProj[16];
    float targetSizeAndInv[4]; // xy = (width, height), zw = (1/width, 1/height)
    float flags[4];            // x = historyReset, y = mobileCount, z = clearReactive, w = 0
    float mobileRects[kDioramaMaxMobileMotionRects][4];
    float mobileVelAndFlags[kDioramaMaxMobileMotionRects][4];
};

static inline float SafeScale(float s)
{
    return (std::fabs(s) > 1e-4f) ? s : 1.0f;
}

} // namespace

glm::mat4 DioramaMotion_BuildOrthoProjection(const DioramaOrthoCameraState &cam)
{
    const float vpW = (cam.viewportWidth > 0) ? float(cam.viewportWidth) : 1.0f;
    const float vpH = (cam.viewportHeight > 0) ? float(cam.viewportHeight) : 1.0f;
    const float leftBase = float(cam.viewportX);
    const float topBase = float(cam.viewportY);
    const float right = leftBase + vpW;
    const float bottom = topBase + vpH;

    // Matches ComputePass1bOrthoZO / RenderGPUExecute::UpdateViewParams exactly,
    // with a degenerate-span guard when scale approaches 0.5.
    const float scale = SafeScale(cam.sceneScale);
    const float scaledRight = right * scale;
    const float scaledLeft = leftBase * scale - (scaledRight - right);
    const float scaledBottom = bottom * scale;
    const float scaledTop = topBase * scale - (scaledBottom - bottom);

    const float nearZ = float(cam.nearZ);
    const float farZ = (cam.farZ != cam.nearZ) ? float(cam.farZ) : (nearZ + 2048.0f);

    if (std::fabs(scaledRight - scaledLeft) < 1e-3f || std::fabs(scaledBottom - scaledTop) < 1e-3f)
    {
        return glm::orthoZO(leftBase, right, bottom, topBase, nearZ, farZ);
    }

    return glm::orthoZO(scaledLeft, scaledRight, scaledBottom, scaledTop, nearZ, farZ);
}

glm::mat4 DioramaMotion_BuildOrthoViewProj(const DioramaOrthoCameraState &cam)
{
    const glm::mat4 proj = DioramaMotion_BuildOrthoProjection(cam);
    const glm::mat4 view = glm::translate(
        glm::mat4(1.0f), glm::vec3(-cam.worldOriginPxX, -cam.worldOriginPxY, 0.0f));
    return proj * view;
}

glm::vec2 DioramaMotion_ProjectWorldToUV(
    const DioramaOrthoCameraState &cam, const glm::vec3 &worldPosPx)
{
    const glm::mat4 vp = DioramaMotion_BuildOrthoViewProj(cam);
    const glm::vec4 clip = vp * glm::vec4(worldPosPx, 1.0f);
    const float invW = (std::fabs(clip.w) > 1e-6f) ? (1.0f / clip.w) : 1.0f;
    const float ndcX = clip.x * invW;
    const float ndcY = clip.y * invW;
    // Metal top-left UV origin: ndc (-1, +1) -> uv (0, 0), ndc (+1, -1) -> uv (1, 1).
    return glm::vec2(ndcX * 0.5f + 0.5f, 0.5f - ndcY * 0.5f);
}

glm::vec2 DioramaMotion_ComputePointVelocityUV(
    const DioramaOrthoCameraState &prevCam,
    const DioramaOrthoCameraState &currCam,
    const glm::vec3 &prevWorldPx,
    const glm::vec3 &currWorldPx,
    bool historyReset)
{
    if (historyReset)
    {
        return glm::vec2(0.0f, 0.0f);
    }
    const glm::vec2 prevUV = DioramaMotion_ProjectWorldToUV(prevCam, prevWorldPx);
    const glm::vec2 currUV = DioramaMotion_ProjectWorldToUV(currCam, currWorldPx);
    return currUV - prevUV;
}

glm::vec2 DioramaMotion_ComputePointVelocityPx(
    const DioramaOrthoCameraState &prevCam,
    const DioramaOrthoCameraState &currCam,
    const glm::vec3 &prevWorldPx,
    const glm::vec3 &currWorldPx,
    uint32_t targetWidth,
    uint32_t targetHeight,
    bool historyReset)
{
    if (historyReset || targetWidth == 0u || targetHeight == 0u)
    {
        return glm::vec2(0.0f, 0.0f);
    }
    const glm::vec2 velUV =
        DioramaMotion_ComputePointVelocityUV(prevCam, currCam, prevWorldPx, currWorldPx, false);
    return glm::vec2(velUV.x * float(targetWidth), velUV.y * float(targetHeight));
}

glm::vec2 DioramaMotion_ComputeMobileStepVelocityUV(
    const DioramaOrthoCameraState &prevCam,
    const glm::vec2 &prevFloatOffsetPx,
    const glm::vec2 &currFloatOffsetPx,
    const glm::vec2 &tileStepDeltaPx)
{
    const glm::vec2 worldDeltaPx = (currFloatOffsetPx - prevFloatOffsetPx) + tileStepDeltaPx;
    const glm::vec2 uv0 = DioramaMotion_ProjectWorldToUV(prevCam, glm::vec3(0.0f, 0.0f, 0.0f));
    const glm::vec2 uv1 =
        DioramaMotion_ProjectWorldToUV(prevCam, glm::vec3(worldDeltaPx.x, worldDeltaPx.y, 0.0f));
    return uv1 - uv0;
}

uint32_t DioramaMotion_DetectHistoryReset(
    const DioramaOrthoCameraState &prevCam,
    const DioramaOrthoCameraState &currCam,
    bool hasPrev,
    bool explicitReset,
    float teleportThresholdPx)
{
    uint32_t flags = DioramaHistoryReset_None;
    if (!hasPrev)
    {
        flags |= DioramaHistoryReset_FirstFrame;
    }
    if (explicitReset)
    {
        flags |= DioramaHistoryReset_Explicit;
    }
    if (!hasPrev)
    {
        return flags;
    }
    if (currCam.mapIndex != prevCam.mapIndex)
    {
        flags |= DioramaHistoryReset_MapChanged;
    }
    const float dx = currCam.worldOriginPxX - prevCam.worldOriginPxX;
    const float dy = currCam.worldOriginPxY - prevCam.worldOriginPxY;
    const float dist = std::sqrt(dx * dx + dy * dy);
    if (currCam.teleportGeneration != prevCam.teleportGeneration ||
        (teleportThresholdPx > 0.0f && dist > teleportThresholdPx))
    {
        flags |= DioramaHistoryReset_Teleport;
    }
    if (std::fabs(currCam.sceneScale - prevCam.sceneScale) > 1e-4f)
    {
        flags |= DioramaHistoryReset_ZoomChanged;
    }
    if (currCam.viewportX != prevCam.viewportX || currCam.viewportY != prevCam.viewportY ||
        currCam.viewportWidth != prevCam.viewportWidth ||
        currCam.viewportHeight != prevCam.viewportHeight)
    {
        flags |= DioramaHistoryReset_ViewportResized;
    }
    if (currCam.rendererTier != prevCam.rendererTier)
    {
        flags |= DioramaHistoryReset_RendererTierChanged;
    }
    if (currCam.maxDrawZ != prevCam.maxDrawZ || currCam.noDrawRoof != prevCam.noDrawRoof)
    {
        flags |= DioramaHistoryReset_RoofCutawayChanged;
    }
    return flags;
}

MotionVectorPass::MotionVectorPass()
    : m_computePipeline(nullptr)
    , m_initialized(false)
    , m_hasPrevCam(false)
    , m_explicitResetPending(false)
    , m_historyResetFlags(DioramaHistoryReset_FirstFrame)
    , m_targetWidth(0u)
    , m_targetHeight(0u)
    , m_prevViewProj(1.0f)
    , m_currViewProj(1.0f)
    , m_prevViewProjInvCurrViewProj(1.0f)
    , m_mobileCount(0u)
{
    memset(m_mobileInputs, 0, sizeof(m_mobileInputs));
}

MotionVectorPass::~MotionVectorPass()
{
    m_computePipeline = nullptr;
    m_initialized = false;
}

bool MotionVectorPass::Init(SDL_GPUDevice *device)
{
    if (m_initialized)
    {
        return true;
    }
    if (device == nullptr)
    {
        return false;
    }

#ifndef XUO_HEADLESS_UNIT_TEST
#if defined(XUO_DIORAMA_HAS_MOTION_METALLIB)
    const SDL_GPUShaderFormat supported = SDL_GetGPUShaderFormats(device);
    if ((supported & SDL_GPU_SHADERFORMAT_METALLIB) == 0u)
    {
        Warning(
            Renderer,
            "MotionVectorPass: SDL_GPU device does not advertise METALLIB format (formats=0x%x)",
            supported);
        return false;
    }

    SDL_GPUComputePipelineCreateInfo info = {};
    info.code = kDioramaMotionVectorsMetallib;
    info.code_size = kDioramaMotionVectorsMetallib_size;
    info.entrypoint = "cs_diorama_motion_vectors";
    info.format = SDL_GPU_SHADERFORMAT_METALLIB;
    info.num_samplers = 1u;
    info.num_readonly_storage_textures = 0u;
    info.num_readonly_storage_buffers = 0u;
    info.num_readwrite_storage_textures = 2u; // [0]=MotionVectors(RG16F), [1]=ReactiveMask(R8)
    info.num_readwrite_storage_buffers = 0u;
    info.num_uniform_buffers = 1u;
    info.threadcount_x = 8u;
    info.threadcount_y = 8u;
    info.threadcount_z = 1u;

    m_computePipeline = SDL_CreateGPUComputePipeline(device, &info);
    if (m_computePipeline == nullptr)
    {
        Error(
            Renderer,
            "MotionVectorPass: SDL_CreateGPUComputePipeline(cs_diorama_motion_vectors) failed: %s",
            SDL_GetError());
        return false;
    }

    m_initialized = true;
    Info(
        Renderer,
        "MOD-039 MotionVectorPass initialized (offline metallib: %zu B)",
        kDioramaMotionVectorsMetallib_size);
    return true;
#else
    (void)device;
    return false;
#endif
#else
    m_initialized = true;
    return true;
#endif
}

void MotionVectorPass::Shutdown(SDL_GPUDevice *device)
{
#ifndef XUO_HEADLESS_UNIT_TEST
    if (device != nullptr && m_computePipeline != nullptr)
    {
        SDL_ReleaseGPUComputePipeline(device, m_computePipeline);
    }
#else
    (void)device;
#endif
    m_computePipeline = nullptr;
    m_initialized = false;
    m_hasPrevCam = false;
    m_explicitResetPending = false;
    m_historyResetFlags = DioramaHistoryReset_FirstFrame;
    m_targetWidth = 0u;
    m_targetHeight = 0u;
    m_mobileCount = 0u;
}

void MotionVectorPass::RequestHistoryReset()
{
    m_explicitResetPending = true;
}

uint32_t MotionVectorPass::BeginFrame(
    const DioramaOrthoCameraState &currCam, uint32_t targetWidth, uint32_t targetHeight)
{
    const bool sizeChanged =
        m_hasPrevCam && (targetWidth != m_targetWidth || targetHeight != m_targetHeight);
    m_historyResetFlags = DioramaMotion_DetectHistoryReset(
        m_currCam, currCam, m_hasPrevCam, m_explicitResetPending);
    if (sizeChanged)
    {
        m_historyResetFlags |= DioramaHistoryReset_ViewportResized;
    }
    m_explicitResetPending = false;

    if (m_hasPrevCam)
    {
        m_prevCam = m_currCam;
        m_prevViewProj = m_currViewProj;
    }
    else
    {
        m_prevCam = currCam;
        m_prevViewProj = DioramaMotion_BuildOrthoViewProj(currCam);
    }

    m_currCam = currCam;
    m_currViewProj = DioramaMotion_BuildOrthoViewProj(currCam);
    m_targetWidth = targetWidth;
    m_targetHeight = targetHeight;

    if (m_historyResetFlags != DioramaHistoryReset_None)
    {
        m_prevViewProjInvCurrViewProj = glm::mat4(1.0f);
    }
    else
    {
        m_prevViewProjInvCurrViewProj = m_prevViewProj * glm::inverse(m_currViewProj);
    }

    m_hasPrevCam = true;
    return m_historyResetFlags;
}

void MotionVectorPass::ClearMobileMotions()
{
    m_mobileCount = 0u;
}

bool MotionVectorPass::AddMobileMotion(const DioramaMobileMotionInput &mob)
{
    if (m_mobileCount >= kDioramaMaxMobileMotionRects)
    {
        return false;
    }
    m_mobileInputs[m_mobileCount++] = mob;
    return true;
}

bool MotionVectorPass::Execute(
    SDL_GPUCommandBuffer *cmdBuf,
    const DioramaGBuffer &gbuffer,
    SDL_GPUSampler *nearestSampler,
    bool clearReactiveMask)
{
    if (!m_initialized || cmdBuf == nullptr || !gbuffer.IsAllocated() || nearestSampler == nullptr)
    {
        m_mobileCount = 0u;
        return false;
    }

    const uint32_t width = gbuffer.GetWidth();
    const uint32_t height = gbuffer.GetHeight();
    if (width == 0u || height == 0u)
    {
        m_mobileCount = 0u;
        return false;
    }

#ifndef XUO_HEADLESS_UNIT_TEST
    if (m_computePipeline == nullptr)
    {
        m_mobileCount = 0u;
        return false;
    }

    SDL_GPUTexture *depthTex = gbuffer.GetDepth();
    SDL_GPUTexture *motionTex = gbuffer.GetMotionVectors();
    SDL_GPUTexture *reactiveTex = gbuffer.GetReactiveMask();
    if (depthTex == nullptr || motionTex == nullptr || reactiveTex == nullptr)
    {
        m_mobileCount = 0u;
        return false;
    }

    MotionVectorGpuUniforms u = {};
    memcpy(
        u.prevViewProjInvCurrViewProj,
        glm::value_ptr(m_prevViewProjInvCurrViewProj),
        sizeof(u.prevViewProjInvCurrViewProj));
    u.targetSizeAndInv[0] = float(width);
    u.targetSizeAndInv[1] = float(height);
    u.targetSizeAndInv[2] = 1.0f / float(width);
    u.targetSizeAndInv[3] = 1.0f / float(height);
    u.flags[0] = WasHistoryResetThisFrame() ? 1.0f : 0.0f;
    u.flags[1] = float(m_mobileCount);
    u.flags[2] = clearReactiveMask ? 1.0f : 0.0f;
    u.flags[3] = 0.0f;

    for (uint32_t i = 0u; i < m_mobileCount && i < kDioramaMaxMobileMotionRects; ++i)
    {
        const DioramaMobileMotionInput &mob = m_mobileInputs[i];
        const glm::vec2 stepUV = WasHistoryResetThisFrame()
            ? glm::vec2(0.0f, 0.0f)
            : DioramaMotion_ComputeMobileStepVelocityUV(
                  m_prevCam,
                  glm::vec2(mob.prevFloatOffsetPxX, mob.prevFloatOffsetPxY),
                  glm::vec2(mob.currFloatOffsetPxX, mob.currFloatOffsetPxY),
                  glm::vec2(mob.tileStepDeltaPxX, mob.tileStepDeltaPxY));
        u.mobileRects[i][0] = mob.minU;
        u.mobileRects[i][1] = mob.minV;
        u.mobileRects[i][2] = mob.maxU;
        u.mobileRects[i][3] = mob.maxV;
        u.mobileVelAndFlags[i][0] = stepUV.x;
        u.mobileVelAndFlags[i][1] = stepUV.y;
        u.mobileVelAndFlags[i][2] = DioramaGBuffer_EncodeReactiveMask(mob.reactiveFlags);
        u.mobileVelAndFlags[i][3] = 1.0f;
    }

    SDL_GPUStorageTextureReadWriteBinding rwBindings[2] = {};
    rwBindings[0].texture = motionTex;
    rwBindings[0].mip_level = 0u;
    rwBindings[0].layer = 0u;
    rwBindings[0].cycle = true;
    rwBindings[1].texture = reactiveTex;
    rwBindings[1].mip_level = 0u;
    rwBindings[1].layer = 0u;
    rwBindings[1].cycle = clearReactiveMask;

    SDL_GPUComputePass *pass = SDL_BeginGPUComputePass(cmdBuf, rwBindings, 2u, nullptr, 0u);
    if (pass == nullptr)
    {
        m_mobileCount = 0u;
        return false;
    }

    SDL_BindGPUComputePipeline(pass, m_computePipeline);

    SDL_GPUTextureSamplerBinding depthBinding = {};
    depthBinding.texture = depthTex;
    depthBinding.sampler = nearestSampler;
    SDL_BindGPUComputeSamplers(pass, 0u, &depthBinding, 1u);

    SDL_PushGPUComputeUniformData(cmdBuf, 0u, &u, uint32_t(sizeof(u)));

    const uint32_t groupsX = (width + 7u) / 8u;
    const uint32_t groupsY = (height + 7u) / 8u;
    SDL_DispatchGPUCompute(pass, groupsX, groupsY, 1u);
    SDL_EndGPUComputePass(pass);
    m_mobileCount = 0u;
    return true;
#else
    (void)clearReactiveMask;
    m_mobileCount = 0u;
    return true;
#endif
}
