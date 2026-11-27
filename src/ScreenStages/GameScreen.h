// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#pragma once

#include <cmath>
#include <cstdint>
#include <cstdlib>

namespace SmoothCameraMath
{

constexpr float kDefaultFollowTauSec = 0.085f;
constexpr float kDefaultZoomTauSec = 0.065f;
constexpr float kMaxDeltaSec = 0.1f;
constexpr float kMinZoomScale = 0.7f;
constexpr float kMaxZoomScale = 2.3f;
constexpr float kZoomSnapEpsilon = 1e-4f;
constexpr float kCamSnapEpsilonPx = 0.005f;
constexpr int kTeleportSnapTileThreshold = 3;
constexpr float kTeleportSnapWorldPxThreshold = 154.0f; // > 3.5 isometric tiles (3.5 * 44px)
constexpr int kTeleportSnapZThreshold = 24;

inline float ClampDeltaSec(double rawDtSec)
{
    if (rawDtSec <= 0.0)
    {
        return 0.0f;
    }
    if (rawDtSec > static_cast<double>(kMaxDeltaSec))
    {
        return kMaxDeltaSec;
    }
    return static_cast<float>(rawDtSec);
}

inline float ClampZoomScale(float scale)
{
    if (scale < kMinZoomScale)
    {
        return kMinZoomScale;
    }
    if (scale > kMaxZoomScale)
    {
        return kMaxZoomScale;
    }
    return scale;
}

inline float ExpDampAlpha(float dtSec, float tauSec)
{
    if (dtSec <= 0.0f)
    {
        return 0.0f;
    }
    if (tauSec <= 0.0f)
    {
        return 1.0f;
    }
    const float alpha = 1.0f - std::exp(-dtSec / tauSec);
    if (alpha < 0.0f)
    {
        return 0.0f;
    }
    if (alpha > 1.0f)
    {
        return 1.0f;
    }
    return alpha;
}

inline bool ShouldSnapCamera(
    bool initialized,
    bool smoothEnabled,
    bool mapOrPlayerChanged,
    bool externalReset,
    int prevTileX,
    int prevTileY,
    int prevTileZ,
    int curTileX,
    int curTileY,
    int curTileZ,
    float curCamWorldX,
    float curCamWorldY,
    float targetWorldX,
    float targetWorldY)
{
    if (!initialized || !smoothEnabled || mapOrPlayerChanged || externalReset)
    {
        return true;
    }
    if (std::abs(curTileX - prevTileX) > kTeleportSnapTileThreshold ||
        std::abs(curTileY - prevTileY) > kTeleportSnapTileThreshold ||
        std::abs(curTileZ - prevTileZ) > kTeleportSnapZThreshold)
    {
        return true;
    }
    const float dx = targetWorldX - curCamWorldX;
    const float dy = targetWorldY - curCamWorldY;
    if ((dx * dx + dy * dy) > (kTeleportSnapWorldPxThreshold * kTeleportSnapWorldPxThreshold))
    {
        return true;
    }
    return false;
}

inline void StepDampedCamera(
    float &camWorldX,
    float &camWorldY,
    float targetWorldX,
    float targetWorldY,
    float dtSec,
    bool snapNow,
    float tauSec = kDefaultFollowTauSec)
{
    if (snapNow)
    {
        camWorldX = targetWorldX;
        camWorldY = targetWorldY;
        return;
    }
    const float alpha = ExpDampAlpha(dtSec, tauSec);
    camWorldX += (targetWorldX - camWorldX) * alpha;
    camWorldY += (targetWorldY - camWorldY) * alpha;
    if (std::fabs(targetWorldX - camWorldX) < kCamSnapEpsilonPx &&
        std::fabs(targetWorldY - camWorldY) < kCamSnapEpsilonPx)
    {
        camWorldX = targetWorldX;
        camWorldY = targetWorldY;
    }
}

struct CameraOffsetSplit
{
    int intOffsetX = 0;
    int intOffsetY = 0;
    float fracX = 0.0f;
    float fracY = 0.0f;
};

// Decomposes desired continuous camera offset into nearest-integer WindowDrawOffsetX/Y
// plus fractional residual (fracX, fracY) in [-0.5f, +0.5f] applied via ModelViewTranslation
// so that DrawX + fracX == RealDrawX - desiredOffsetX exactly.
inline CameraOffsetSplit SplitCameraOffset(float desiredOffsetX, float desiredOffsetY)
{
    CameraOffsetSplit out;
    out.intOffsetX = static_cast<int>(std::lround(desiredOffsetX));
    out.intOffsetY = static_cast<int>(std::lround(desiredOffsetY));
    out.fracX = static_cast<float>(out.intOffsetX) - desiredOffsetX;
    out.fracY = static_cast<float>(out.intOffsetY) - desiredOffsetY;
    if (std::fabs(out.fracX) < 1e-5f)
    {
        out.fracX = 0.0f;
    }
    if (std::fabs(out.fracY) < 1e-5f)
    {
        out.fracY = 0.0f;
    }
    return out;
}

inline float StepEasedZoom(
    float currentScale,
    float targetScale,
    float dtSec,
    bool smoothEnabled,
    float tauSec = kDefaultZoomTauSec)
{
    const float clampedTarget = ClampZoomScale(targetScale);
    if (!smoothEnabled)
    {
        return clampedTarget;
    }
    const float clampedCurrent = ClampZoomScale(currentScale);
    const float alpha = ExpDampAlpha(dtSec, tauSec);
    float next = clampedCurrent + (clampedTarget - clampedCurrent) * alpha;
    if (std::fabs(clampedTarget - next) < kZoomSnapEpsilon)
    {
        next = clampedTarget;
    }
    return ClampZoomScale(next);
}

// Maps logical window mouse coordinates into world DrawX/DrawY picking space,
// inverting active world zoom scale and fractional smooth-camera translation.
// Both SDL3 mouse coords and GameWindowPos/Width/Height live in logical window
// pixels at 1x and 2x Retina pixelScale, keeping picking exact at any density.
inline void MapMouseToWorldDrawSpace(
    float mouseX,
    float mouseY,
    float winPosX,
    float winPosY,
    float winW,
    float winH,
    float scale,
    bool useScaling,
    float camFracX,
    float camFracY,
    float &outDrawX,
    float &outDrawY)
{
    float wx = mouseX;
    float wy = mouseY;
    if (useScaling && scale != 1.0f && winW > 0.0f && winH > 0.0f)
    {
        const float left = winPosX + winW * (1.0f - scale);
        const float right = (winPosX + winW) * scale;
        const float top = winPosY + winH * (1.0f - scale);
        const float bottom = (winPosY + winH) * scale;
        wx = left + (mouseX - winPosX) * (right - left) / winW;
        wy = top + (mouseY - winPosY) * (bottom - top) / winH;
    }
    outDrawX = wx - camFracX;
    outDrawY = wy - camFracY;
}

// Applies a 2D sub-pixel translation T(fracX, fracY, 0) on the right of a column-major
// OpenGL orthographic projection matrix P: P' = P * T(fracX, fracY, 0), so Pass 1b
// custom shaders reading state.projection match ModelViewTranslation(fracX, fracY, 0).
inline void ApplyOrthoSubPixelTranslation(float projection[16], float fracX, float fracY)
{
    if (projection == nullptr)
    {
        return;
    }
    projection[12] += projection[0] * fracX;
    projection[13] += projection[5] * fracY;
}

} // namespace SmoothCameraMath

#if !defined(XUO_MOD018_MATH_ONLY)

#include "../Platform.h"
#include "BaseScreen.h"
#include "../Gumps/GumpScreenGame.h"
#include "../Globals.h" // MAX_OBJECT_HANDLES, NAX_LIGHT_SOURCES

class CGameObject;
struct HD2DFrameDesc;

struct RENDER_VARIABLES_FOR_GAME_WINDOW
{
    int GameWindowPosX;
    int GameWindowPosY;

    int GameWindowWidth;
    int GameWindowHeight;

    int GameWindowScaledWidth;
    int GameWindowScaledHeight;

    int GameWindowScaledOffsetX;
    int GameWindowScaledOffsetY;

    int GameWindowCenterX;
    int GameWindowCenterY;

    int WindowDrawOffsetX;
    int WindowDrawOffsetY;

    int RealMinRangeX;
    int RealMaxRangeX;
    int RealMinRangeY;
    int RealMaxRangeY;

    int MinBlockX;
    int MinBlockY;
    int MaxBlockX;
    int MaxBlockY;

    int MinPixelsX;
    int MaxPixelsX;
    int MinPixelsY;
    int MaxPixelsY;

    int PlayerX;
    int PlayerY;
    int PlayerZ;
};

struct LIGHT_DATA
{
    uint8_t ID;
    uint16_t Color;
    int DrawX;
    int DrawY;
    int16_t WorldX;
    int16_t WorldY;
    int8_t WorldZ;
    uint16_t Graphic;
    uint32_t Serial;
    float Radius;
    float R;
    float G;
    float B;
    float Intensity;
    float FlickerPhase;
    float FlickerAmp;
    uint8_t Kind;
};

struct RENDER_OBJECT_DATA
{
    class CRenderWorldObject *Object;
    uint16_t GrayColor;
};

struct OBJECT_HITS_INFO
{
    int X;
    int Y;
    uint16_t Color;
    int Width;
    uint16_t HealthColor;
    CTextSprite *HitsTexture;
    float SubX;
    float SubY;
};

class CGameScreen : public CBaseScreen
{
public:
    bool UseLight = false;
    bool RenderListInitalized = false;
    bool UpdateDrawPos = false;
    int RenderIndex = 1;
    uint8_t EarthquakeMagnitude = 0;

private:
    CGameObject *m_ObjectHandlesList[MAX_OBJECT_HANDLES];
    LIGHT_DATA m_Light[MAX_LIGHT_SOURCES];
    std::vector<RENDER_OBJECT_DATA> m_RenderList;

    int m_ObjectHandlesCount = 0;
    int m_RenderListCount = 0;
    int m_LightCount = 0;
    bool m_LightPrePassDone = false;
    int m_MaxDrawZ = 0;
    uint32_t m_ProcessAlphaTimer = 0;
    bool m_CanProcessAlpha = false;
    bool m_Maximized = false;

    // MOD-018: Sub-pixel smooth camera follow & eased zoom state
    double m_SmoothLastTickSec = 0.0;
    bool m_SmoothCameraInitialized = false;
    float m_SmoothCamWorldX = 0.0f;
    float m_SmoothCamWorldY = 0.0f;
    float m_SmoothCamFracX = 0.0f;
    float m_SmoothCamFracY = 0.0f;
    int m_SmoothCamLastMap = -1;
    uint32_t m_SmoothCamLastPlayerSerial = 0;
    uint32_t m_SmoothCamLastResetGen = 0;
    int m_SmoothCamLastTileX = 0;
    int m_SmoothCamLastTileY = 0;
    int m_SmoothCamLastTileZ = 0;
    float m_TargetGlobalScale = 1.0f;
    float m_LastAppliedGlobalScale = 1.0f;
    bool m_TargetZoomInitialized = false;

    void PreRender();
    void RunHD2DPrePass();
    void CollectCharacterHitsBar(class CRenderWorldObject *obj, int x, int y);
    void DrawGameWindow(bool render);
    void DrawGameWindowHD2D(const HD2DFrameDesc &frameDesc);
    void DrawHoistedWorldUI(bool isGhost, uint32_t deathScreenTimer);
    void DrawGameWindowLight();
    void DrawGameWindowText(bool render);
    void ApplyTransparentFoliageToUnion(uint16_t graphic, int x, int y, int z);
    void CheckFoliageUnion(uint16_t graphic, int x, int y, int z);

    void AddTileToRenderList(
        class CRenderWorldObject *obj,
        int worldX,
        int worldY,
        bool useObjectHandles,
        int maxZ = 150);

    void AddOffsetCharacterTileToRenderList(class CGameObject *obj, bool useObjectHandles);

    class CGumpScreenGame m_GameScreenGump;

    std::vector<OBJECT_HITS_INFO> m_HitsStack;

public:
    CGameScreen();
    virtual ~CGameScreen() override;

    static const uint8_t ID_SMOOTH_GS_LOGOUT = 1;

    void SetMaximized(bool maximized);
    void UpdateMaxDrawZ();
    int GetMaxDrawZ() const { return m_MaxDrawZ; }
    virtual void ProcessSmoothAction(uint8_t action = 0xFF) override;
    void CalculateGameWindowBounds();
    void CalculateRenderList();
    virtual void Init() override;
    virtual void InitToolTip() override;
    void
    AddLight(class CRenderWorldObject *rwo, class CRenderWorldObject *lightObject, int x, int y);
    void AddEffectLight(class CGameEffect *effect, int x, int y);
    virtual void PrepareContent() override;
    virtual void Render() override;
    virtual void SelectObject() override;
    virtual void OnLeftMouseButtonDown() override;
    virtual void OnLeftMouseButtonUp() override;
    virtual bool OnLeftMouseButtonDoubleClick() override;
    virtual void OnRightMouseButtonDown() override;
    virtual void OnRightMouseButtonUp() override;
    virtual bool OnRightMouseButtonDoubleClick() override;
    virtual void OnMidMouseButtonDown() override {}
    virtual void OnMidMouseButtonUp() override {}
    virtual bool OnMidMouseButtonDoubleClick() override { return false; }
    virtual void OnMidMouseButtonScroll(bool up) override;
    virtual void OnDragging() override;
    virtual void OnTextInput(const TextEvent &ev) override;
    virtual void OnKeyDown(const KeyEvent &ev) override;
    virtual void OnKeyUp(const KeyEvent &ev) override;
};

extern CGameScreen g_GameScreen;
extern RENDER_VARIABLES_FOR_GAME_WINDOW g_RenderBounds;

#endif // !defined(XUO_MOD018_MATH_ONLY)
