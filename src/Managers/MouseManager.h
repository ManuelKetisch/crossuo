// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace ModernInputGate
{

struct SafetyGateState
{
    bool inGameState = false;
    bool hasPlayerAndWorld = false;
    bool windowActive = false;
    bool consoleNeedEnter = false;
    bool hasTextEntryFocus = false;
    bool isTargeting = false;
    bool modernHudWantsKeyboard = false;
    bool assistantWindowVisible = false;
    bool hasBlockingModifier = false;
};

// Pure null-safe gameplay input gate for optional WASD and Contextual Interact (F).
// Returns true ONLY when the player is actively in-world, the game window is focused,
// chat requires Enter, no text entry / gump input / Modern HUD / Assistant UI / target
// cursor is active, and no Ctrl/Alt/GUI modifier is held.
inline bool CanProcessModernGameplayInput(const SafetyGateState &state)
{
    return state.inGameState &&
           state.hasPlayerAndWorld &&
           state.windowActive &&
           state.consoleNeedEnter &&
           !state.hasTextEntryFocus &&
           !state.isTargeting &&
           !state.modernHudWantsKeyboard &&
           !state.assistantWindowVisible &&
           !state.hasBlockingModifier;
}

inline bool CanProcessWasdMovement(
    bool wasdEnabled,
    const SafetyGateState &state,
    bool movingFromMouse,
    bool autoMoving,
    bool autoWalking)
{
    return wasdEnabled &&
           CanProcessModernGameplayInput(state) &&
           !movingFromMouse &&
           !autoMoving &&
           !autoWalking;
}

inline bool CanProcessContextualInteract(
    bool contextualInteractEnabled,
    const SafetyGateState &state,
    bool objectInHand,
    bool isRepeat)
{
    return contextualInteractEnabled &&
           CanProcessModernGameplayInput(state) &&
           !objectInHand &&
           !isRepeat;
}

inline bool ShouldAllowInteractDebounce(
    uint32_t nowTicks,
    uint32_t lastInteractTicks,
    bool hasLastInteract,
    uint32_t minIntervalMs = 250u)
{
    if (!hasLastInteract)
    {
        return true;
    }
    return static_cast<uint32_t>(nowTicks - lastInteractTicks) >= minIntervalMs;
}

// Maps screen-aligned 8-way WASD key states to CrossUO/UO walk direction (0..7),
// or -1 when no net direction is active (including opposite-key cancellation).
// Verified against MouseManager::GetFacing/ProcessWalking and SmoothStepMath:
//   W       (0, -1) -> 7 (UO NW, screen Up:         dx=0,   dy=-44)
//   W + D   (+1,-1) -> 0 (UO N,  screen Up-Right:   dx=+22, dy=-22)
//   D       (+1, 0) -> 1 (UO NE, screen Right:      dx=+44, dy=0)
//   S + D   (+1,+1) -> 2 (UO E,  screen Down-Right: dx=+22, dy=+22)
//   S       (0, +1) -> 3 (UO SE, screen Down:       dx=0,   dy=+44)
//   S + A   (-1,+1) -> 4 (UO S,  screen Down-Left:  dx=-22, dy=+22)
//   A       (-1, 0) -> 5 (UO SW, screen Left:       dx=-44, dy=0)
//   W + A   (-1,-1) -> 6 (UO W,  screen Up-Left:    dx=-22, dy=-22)
inline int ComputeWasdDirection(bool w, bool a, bool s, bool d)
{
    const int dx = (d ? 1 : 0) - (a ? 1 : 0);
    const int dy = (s ? 1 : 0) - (w ? 1 : 0);
    if (dx == 0 && dy == 0)
    {
        return -1;
    }
    if (dx == 0 && dy < 0)
    {
        return 7;
    }
    if (dx > 0 && dy < 0)
    {
        return 0;
    }
    if (dx > 0 && dy == 0)
    {
        return 1;
    }
    if (dx > 0 && dy > 0)
    {
        return 2;
    }
    if (dx == 0 && dy > 0)
    {
        return 3;
    }
    if (dx < 0 && dy > 0)
    {
        return 4;
    }
    if (dx < 0 && dy == 0)
    {
        return 5;
    }
    return 6;
}

// Matches CrossUO's AlwaysRun convention while allowing Shift to toggle walk/run cleanly.
inline bool ComputeWasdRunState(bool alwaysRun, bool shiftHeld)
{
    return alwaysRun != shiftHeld;
}

enum InteractPriority : uint8_t
{
    INTERACT_NONE = 0,
    INTERACT_CORPSE = 1,
    INTERACT_DOOR_OR_CONTAINER = 2,
    INTERACT_NPC = 3,
    INTERACT_USABLE_ITEM = 4
};

struct InteractCandidate
{
    uint32_t serial = 0;
    int dx = 0;
    int dy = 0;
    int dz = 0;
    bool sameMap = true;
    bool isCorpse = false;
    bool isDoor = false;
    bool isContainer = false;
    bool isNpc = false;
    bool isPlayer = false;
    bool isDead = false;
    bool isHostileNpc = false;
    bool isContained = false;
    bool isHidden = false;
    bool isInternal = false;
    bool isMultiBody = false;
};

inline int InteractChebyshevDistance(const InteractCandidate &c)
{
    const int ax = std::abs(c.dx);
    const int ay = std::abs(c.dy);
    return (ax > ay) ? ax : ay;
}

inline int InteractDistSq(const InteractCandidate &c)
{
    return (c.dx * c.dx) + (c.dy * c.dy);
}

inline InteractPriority ClassifyInteractCandidate(
    const InteractCandidate &c, int maxRangeTiles = 2, int maxDeltaZ = 18)
{
    if (c.serial == 0u || !c.sameMap || c.isPlayer || c.isContained || c.isHidden)
    {
        return INTERACT_NONE;
    }
    if (InteractChebyshevDistance(c) > maxRangeTiles || std::abs(c.dz) > maxDeltaZ)
    {
        return INTERACT_NONE;
    }
    if (c.isNpc)
    {
        if (c.isDead || c.isHostileNpc)
        {
            return INTERACT_NONE;
        }
        return INTERACT_NPC;
    }
    if (c.isMultiBody || c.isInternal)
    {
        return INTERACT_NONE;
    }
    if (c.isCorpse)
    {
        return INTERACT_CORPSE;
    }
    if (c.isDoor || c.isContainer)
    {
        return INTERACT_DOOR_OR_CONTAINER;
    }
    return INTERACT_USABLE_ITEM;
}

inline bool IsBetterInteractCandidate(
    InteractPriority candPrio,
    const InteractCandidate &cand,
    InteractPriority bestPrio,
    const InteractCandidate &best)
{
    if (candPrio == INTERACT_NONE)
    {
        return false;
    }
    if (bestPrio == INTERACT_NONE)
    {
        return true;
    }
    if (candPrio != bestPrio)
    {
        return candPrio < bestPrio;
    }
    const int candCheb = InteractChebyshevDistance(cand);
    const int bestCheb = InteractChebyshevDistance(best);
    if (candCheb != bestCheb)
    {
        return candCheb < bestCheb;
    }
    const int candSq = InteractDistSq(cand);
    const int bestSq = InteractDistSq(best);
    if (candSq != bestSq)
    {
        return candSq < bestSq;
    }
    const int candAz = std::abs(cand.dz);
    const int bestAz = std::abs(best.dz);
    if (candAz != bestAz)
    {
        return candAz < bestAz;
    }
    return cand.serial < best.serial;
}

inline uint32_t SelectBestInteractSerial(
    const InteractCandidate *candidates,
    size_t count,
    int maxRangeTiles = 2,
    int maxDeltaZ = 18)
{
    InteractPriority bestPrio = INTERACT_NONE;
    InteractCandidate bestCand;
    for (size_t i = 0; i < count; ++i)
    {
        const InteractPriority prio =
            ClassifyInteractCandidate(candidates[i], maxRangeTiles, maxDeltaZ);
        if (IsBetterInteractCandidate(prio, candidates[i], bestPrio, bestCand))
        {
            bestPrio = prio;
            bestCand = candidates[i];
        }
    }
    return (bestPrio != INTERACT_NONE) ? bestCand.serial : 0u;
}

} // namespace ModernInputGate

#if !defined(XUO_MOD020_PURE_ONLY)

#include "../Globals.h"
#include "../Point.h"
#include <stdint.h>

struct CRenderTexture;

extern uint16_t g_CursorData[2][16];

class CMouseManager
{
public:
    CPoint2Di RealPosition = CPoint2Di();
    CPoint2Di Position = CPoint2Di();
    CPoint2Di LeftDropPosition = CPoint2Di();

    bool LeftButtonPressed = false;
    bool RightButtonPressed = false;
    bool MidButtonPressed = false;
    bool Dragging = false;
    int DoubleClickDelay = 350;
    bool CancelDoubleClick = false;

    uint32_t LastLeftButtonClickTimer = 0;
    uint32_t LastRightButtonClickTimer = 0;
    uint32_t LastMidButtonClickTimer = 0;

private:
    int m_CursorOffset[2][16];
    bool m_Hidden = false;
    bool m_CaptureOnX11 = false;
    CPoint2Df m_CaptureWindowStart;
    CPoint2Df m_CaptureDesktopStart;
    uint32_t m_LastContextualInteractTicks = 0;
    bool m_HasContextualInteractTicks = false;

    bool HasPressedButtons() const;
    void SetPosition(float x, float y);
    void UpdateX11Capture();

public:
    CMouseManager() { memset(&m_CursorOffset[0][0], 0, sizeof(m_CursorOffset)); }
    ~CMouseManager() = default;

    void Update();
    void UpdateFromEvent(float x, float y);
    void SyncWindowPosition();
    bool IsButtonPressed(uint8_t button) const;
    void Release();
    void Capture(float windowX, float windowY);
    void CancelCapture();

    CPoint2Di LeftDroppedOffset() const;

    void Hide(bool hide = true) { m_Hidden = hide; };
    bool LoadCursorTextures();
    int Sgn(int val);
    int GetFacing(int x1, int y1, int to_x, int to_y, int current_facing);
    uint16_t GetGameCursor();
    void ProcessWalking();
    void ProcessWasdWalking();
    bool TryContextualInteract(uint32_t nowTicks);
    static ModernInputGate::SafetyGateState CaptureModernInputGateState();
    static bool IsWasdEnabled();
    static bool IsContextualInteractEnabled();
    void Draw(uint16_t id);
    // Overlay mirror support (the assistant draws the cursor above its UI):
    // resolves the rect Draw() uses for the cursor sprite of id - top-left
    // position (Position plus the hotspot offset) and the sprite size - plus
    // the source CRenderTexture for a pixel mirror. false when Draw() would render
    // nothing for this id (unknown cursor index or the art has no texture).
    bool GetCursorDrawRect(uint16_t id, int *x, int *y, int *w, int *h, CRenderTexture **texture);
};

extern CMouseManager g_MouseManager;

#endif // !defined(XUO_MOD020_PURE_ONLY)
