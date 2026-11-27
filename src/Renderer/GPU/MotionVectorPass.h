// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <SDL3/SDL_gpu.h>
#include <glm/glm.hpp>

#include "DioramaGBuffer.h"

// ---------------------------------------------------------------------------
// MOD-039 / ADR-006: Orthographic 2D Screen-Space Motion Vector Pass
//
// Computes 2D UV-space screen velocity (vx, vy) = currUV - prevUV for:
//   1. CrossUO's orthographic camera (glm::orthoZO(..., -1024, 1024)) across
//      panning and zoom frames (reprojection for MOD-041 half-res bilateral
//      temporal froxel fog and temporal-ready MOD-043 IUpscaler contract).
//   2. Per-mobile FloatOffset step velocity (smooth-walk pixel displacement)
//      and upright-sprite R8 reactive-mask stamping.
//   3. Automatic temporal history-reset detection on teleport, map change,
//      zoom change, viewport resize, RendererTier switch, or roof/foliage
//      cutaway changes (ADR-006 §3 #2).
// ---------------------------------------------------------------------------

static constexpr uint32_t kDioramaMaxMobileMotionRects = 32u;

enum DioramaHistoryResetReason : uint32_t
{
    DioramaHistoryReset_None = 0u,
    DioramaHistoryReset_FirstFrame = 1u << 0,
    DioramaHistoryReset_Explicit = 1u << 1,
    DioramaHistoryReset_MapChanged = 1u << 2,
    DioramaHistoryReset_Teleport = 1u << 3,
    DioramaHistoryReset_ZoomChanged = 1u << 4,
    DioramaHistoryReset_ViewportResized = 1u << 5,
    DioramaHistoryReset_RendererTierChanged = 1u << 6,
    DioramaHistoryReset_RoofCutawayChanged = 1u << 7,
};

struct DioramaOrthoCameraState
{
    int32_t viewportX = 0;
    int32_t viewportY = 0;
    int32_t viewportWidth = 0;
    int32_t viewportHeight = 0;
    float sceneScale = 1.0f;
    int32_t nearZ = -1024;
    int32_t farZ = 1024;

    // Continuous orthographic camera origin in logical UO pixels (tile origin + smooth frac).
    float worldOriginPxX = 0.0f;
    float worldOriginPxY = 0.0f;

    // Temporal discontinuity state tokens (ADR-006 §3 #2).
    uint8_t mapIndex = 0u;
    int32_t maxDrawZ = 127;
    bool noDrawRoof = false;
    int32_t rendererTier = kDioramaRendererTierB_Diorama;
    uint32_t teleportGeneration = 0u;
};

struct DioramaMobileMotionInput
{
    // Current upright sprite screen rect in normalized Metal top-left UV [0..1].
    float minU = 0.0f;
    float minV = 0.0f;
    float maxU = 0.0f;
    float maxV = 0.0f;

    // Per-mobile FloatOffset + tile-step world displacement in logical UO pixels since last frame.
    float prevFloatOffsetPxX = 0.0f;
    float prevFloatOffsetPxY = 0.0f;
    float currFloatOffsetPxX = 0.0f;
    float currFloatOffsetPxY = 0.0f;
    float tileStepDeltaPxX = 0.0f;
    float tileStepDeltaPxY = 0.0f;

    // Packed reactive mask flags (default: upright animated sprite).
    uint8_t reactiveFlags = kDioramaReactiveFlag_UprightSprite;
};

// Pure CPU orthographic math helpers (zero SDL3 link dependency; safe under XUO_HEADLESS_UNIT_TEST).
glm::mat4 DioramaMotion_BuildOrthoProjection(const DioramaOrthoCameraState &cam);
glm::mat4 DioramaMotion_BuildOrthoViewProj(const DioramaOrthoCameraState &cam);

// Converts a logical world pixel point (x, y, z) to Metal top-left UV [0..1].
glm::vec2 DioramaMotion_ProjectWorldToUV(
    const DioramaOrthoCameraState &cam, const glm::vec3 &worldPosPx);

// Computes exact 2D motion vector (currUV - prevUV) for a world point moving from prevWorldPx
// to currWorldPx between prevCam and currCam. Returns (0, 0) when historyReset is true.
glm::vec2 DioramaMotion_ComputePointVelocityUV(
    const DioramaOrthoCameraState &prevCam,
    const DioramaOrthoCameraState &currCam,
    const glm::vec3 &prevWorldPx,
    const glm::vec3 &currWorldPx,
    bool historyReset);

// Computes exact 2D motion vector in G-Buffer pixel units (motionUV * (targetW, targetH)).
glm::vec2 DioramaMotion_ComputePointVelocityPx(
    const DioramaOrthoCameraState &prevCam,
    const DioramaOrthoCameraState &currCam,
    const glm::vec3 &prevWorldPx,
    const glm::vec3 &currWorldPx,
    uint32_t targetWidth,
    uint32_t targetHeight,
    bool historyReset);

// Computes the additive UV velocity contributed by a stepping mobile's FloatOffset + tile delta
// in previous camera space so (cameraMotionUV + mobileStepUV) equals exact (currUV - prevUV).
glm::vec2 DioramaMotion_ComputeMobileStepVelocityUV(
    const DioramaOrthoCameraState &prevCam,
    const glm::vec2 &prevFloatOffsetPx,
    const glm::vec2 &currFloatOffsetPx,
    const glm::vec2 &tileStepDeltaPx);

// Evaluates ADR-006 §3 #2 temporal discontinuity bitmask.
uint32_t DioramaMotion_DetectHistoryReset(
    const DioramaOrthoCameraState &prevCam,
    const DioramaOrthoCameraState &currCam,
    bool hasPrev,
    bool explicitReset,
    float teleportThresholdPx = 256.0f);

class MotionVectorPass
{
public:
    MotionVectorPass();
    ~MotionVectorPass();

    MotionVectorPass(const MotionVectorPass &) = delete;
    MotionVectorPass &operator=(const MotionVectorPass &) = delete;

    bool Init(SDL_GPUDevice *device);
    void Shutdown(SDL_GPUDevice *device);
    bool IsReady() const { return m_initialized; }

    // Requests an immediate history reset on the next BeginFrame() call.
    void RequestHistoryReset();

    // Prepares per-frame orthographic reprojection matrices and discontinuity flags.
    // Returns the DioramaHistoryResetReason bitmask (0 == continuous history).
    uint32_t BeginFrame(
        const DioramaOrthoCameraState &currCam, uint32_t targetWidth, uint32_t targetHeight);

    void ClearMobileMotions();
    bool AddMobileMotion(const DioramaMobileMotionInput &mob);
    uint32_t GetMobileMotionCount() const { return m_mobileCount; }

    // Dispatches cs_diorama_motion_vectors into gbuffer.MotionVectors (RG16F) and
    // gbuffer.ReactiveMask (R8_UNORM), sampling gbuffer.Depth (D32F).
    bool Execute(
        SDL_GPUCommandBuffer *cmdBuf,
        const DioramaGBuffer &gbuffer,
        SDL_GPUSampler *nearestSampler,
        bool clearReactiveMask = true);

    bool WasHistoryResetThisFrame() const { return m_historyResetFlags != DioramaHistoryReset_None; }
    uint32_t GetHistoryResetFlags() const { return m_historyResetFlags; }
    const glm::mat4 &GetReprojectionMatrix() const { return m_prevViewProjInvCurrViewProj; }
    const DioramaOrthoCameraState &GetCurrentCamera() const { return m_currCam; }
    const DioramaOrthoCameraState &GetPreviousCamera() const { return m_prevCam; }

private:
    SDL_GPUComputePipeline *m_computePipeline;
    bool m_initialized;
    bool m_hasPrevCam;
    bool m_explicitResetPending;
    uint32_t m_historyResetFlags;
    uint32_t m_targetWidth;
    uint32_t m_targetHeight;
    DioramaOrthoCameraState m_prevCam;
    DioramaOrthoCameraState m_currCam;
    glm::mat4 m_prevViewProj;
    glm::mat4 m_currViewProj;
    glm::mat4 m_prevViewProjInvCurrViewProj;
    DioramaMobileMotionInput m_mobileInputs[kDioramaMaxMobileMotionRects];
    uint32_t m_mobileCount;
};
