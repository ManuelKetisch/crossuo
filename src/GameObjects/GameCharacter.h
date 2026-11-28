// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#pragma once

#include <cmath>
#include <cstdint>

namespace SmoothStepMath
{

struct StepOffsetResult
{
    float floatX = 0.0f;
    float floatY = 0.0f;
    float floatZ = 0.0f;
    int intX = 0;
    int intY = 0;
    int intZ = 0;
};

// Pure C++14 sub-pixel step offset computation for a single isometric tile step.
// Progress is clamped strictly to [0, 1] so moving mobiles never overshoot their
// destination tile before m_Steps.pop_front().
inline StepOffsetResult ComputeSubPixelStepOffsets(
    uint8_t direction, int deltaZ, double elapsedMs, double maxDelayMs, bool roundIntegers)
{
    StepOffsetResult out;
    if (maxDelayMs <= 0.0)
    {
        return out;
    }

    double t = elapsedMs / maxDelayMs;
    if (t < 0.0)
    {
        t = 0.0;
    }
    else if (t > 1.0)
    {
        t = 1.0;
    }

    const float tf = static_cast<float>(t);
    float fx = 0.0f;
    float fy = 0.0f;

    switch (direction & 7u)
    {
        case 0: // North (screen NE)
            fx = 22.0f * tf;
            fy = -22.0f * tf;
            break;
        case 1: // Northeast (screen E)
            fx = 44.0f * tf;
            fy = 0.0f;
            break;
        case 2: // East (screen SE)
            fx = 22.0f * tf;
            fy = 22.0f * tf;
            break;
        case 3: // Southeast (screen S)
            fx = 0.0f;
            fy = 44.0f * tf;
            break;
        case 4: // South (screen SW)
            fx = -22.0f * tf;
            fy = 22.0f * tf;
            break;
        case 5: // Southwest (screen W)
            fx = -44.0f * tf;
            fy = 0.0f;
            break;
        case 6: // West (screen NW)
            fx = -22.0f * tf;
            fy = -22.0f * tf;
            break;
        case 7: // Northwest (screen N)
            fx = 0.0f;
            fy = -44.0f * tf;
            break;
        default:
            break;
    }

    const float fz = static_cast<float>(deltaZ) * 4.0f * tf;

    out.floatX = fx;
    out.floatY = fy;
    out.floatZ = fz;
    if (roundIntegers)
    {
        out.intX = static_cast<int>(std::lround(fx));
        out.intY = static_cast<int>(std::lround(fy));
        out.intZ = static_cast<int>(std::lround(fz));
    }
    else
    {
        out.intX = static_cast<int>(fx);
        out.intY = static_cast<int>(fy);
        out.intZ = static_cast<int>(fz);
    }
    return out;
}

// Clamped overshoot carryover (in ms) across m_Steps.pop_front() when another
// movement step is already queued, eliminating tile-boundary snap-back/pauses.
inline double ComputeStepOvershootMs(double elapsedMs, double maxDelayMs, double nextMaxDelayMs)
{
    if (maxDelayMs <= 0.0 || nextMaxDelayMs <= 0.0 || elapsedMs <= maxDelayMs)
    {
        return 0.0;
    }
    double overshoot = elapsedMs - maxDelayMs;
    const double cap = nextMaxDelayMs * 0.5;
    if (overshoot > cap)
    {
        overshoot = cap;
    }
    return overshoot;
}

} // namespace SmoothStepMath

#if !defined(XUO_MOD018_MATH_ONLY)

#include "GameObject.h"
#include "Globals.h"
#include "GameItem.h"
#include "../Sprite.h"
#include "../Walker/WalkData.h"
#include "../TextEngine/TextContainer.h"

class CGameCharacter : public CGameObject
{
public:
    uint16_t Hits = 0;
    uint16_t MaxHits = 0;
    uint16_t Mana = 0;
    uint16_t MaxMana = 0;
    uint16_t Stam = 0;
    uint16_t MaxStam = 0;
    GENDER Gender = GENDER_MALE;
    RACE_TYPE Race = RT_HUMAN;
    uint8_t Direction = 0;
    uint8_t Notoriety = 0;
    bool CanChangeName = false;
    bool InNameDisplayRange = false;
    uint8_t AnimationInterval = 0;
    uint16_t AnimationFrameCount = 0;
    uint16_t AnimationRepeatMode = 1;
    uint8_t AnimationGroup = AG_INVALID;
    bool AnimationRepeat = false;
    bool AnimationDirection = false;
    bool AnimationPingPong = false;
    bool AnimationFromServer = false;
    uint32_t LastStepSoundTime = 0;
    uint32_t TimeToRandomFidget = 0;
    uint8_t StepSoundOffset = 0;
    int OffsetX = 0; // Sprite Offset
    int OffsetY = 0;
    int OffsetZ = 0;
    float FloatOffsetX = 0.0f; // Continuous sub-pixel step offset (MOD-018)
    float FloatOffsetY = 0.0f;
    float FloatOffsetZ = 0.0f;
    uint32_t PositionResetGeneration = 0; // Incremented on DenyWalk / teleport / external step reset
    uint32_t LastStepTime = 0;
    astr_t Title;
    astr_t Profile;
    bool ProfileReceived = false;
    bool BlockProfile = false;
    uint8_t HitsPercent = 0;

protected:
    void CorrectAnimationGroup(uint16_t graphic, ANIMATION_GROUPS group, uint8_t &animation);
    bool m_Dead = false;
    uint32_t m_OffHandSwingWeapon = 0;
    uint32_t m_OffHandSwingStart = 0;
    uint16_t m_OffHandSwingFrames = 0;
    uint8_t m_OffHandSwingGroup = AG_INVALID;

    // MOD-018: High-resolution step interpolation & external reset detection
    double m_StepStartTimeMs = 0.0;
    uint32_t m_TrackedLastStepTime = 0;
    bool m_StepTimerActive = false;
    bool m_StepValidated = false;
    bool m_HasProcessedPos = false;
    short m_LastProcessedX = 0;
    short m_LastProcessedY = 0;
    char m_LastProcessedZ = 0;
    short m_TrackedStepTargetX = 0;
    short m_TrackedStepTargetY = 0;
    char m_TrackedStepTargetZ = 0;

public:
    CGameCharacter(int serial);
    virtual ~CGameCharacter() override;

    CTextContainer m_DamageTextControl{ CTextContainer(10) };
    std::deque<CWalkData> m_Steps;
    CTextSprite m_HitsTexture;

    virtual void UpdateTextCoordinates() override;
    void UpdateHitsTexture(uint8_t hits);
    void ProcessGargoyleAnims(uint8_t &group);
    int IsSitting();
    virtual void Draw(int x, int y) override;
    virtual void Select(int x, int y) override;
    void OnGraphicChange(int direction = 0) override;
    void ResetAnimationGroup(uint8_t val);
    void SetRandomFidgetAnimation();
    void SetAnimation(
        uint8_t id,
        uint8_t interval = 0,
        uint16_t frameCount = 0,
        uint16_t repeatCount = 0,
        bool repeat = false,
        bool frameDirection = false,
        bool pingPong = false);

    static constexpr uint16_t OffHandSwingRepeatMode = 0x4001;
    CGameItem *GetOffHandWeapon() const;
    void StartOffHandSwing(CGameItem *weapon, uint8_t group, uint16_t frames);
    bool GetOffHandSwing(const CGameItem *weapon, uint8_t &group, uint8_t &frame) const;

    uint16_t GetGraphicForAnimation() override;
    uint8_t GetGroupForAnimation(uint16_t graphic, bool isParent);
    void GetAnimationGroup(ANIMATION_GROUPS group, uint8_t &animation);
    bool Staying() const { return AnimationGroup == AG_INVALID && m_Steps.empty(); }
    bool TestStepNoChangeDirection(uint8_t group);
    virtual bool Walking() { return (LastStepTime > (uint32_t)(g_Ticks - WALKING_DELAY)); }
    virtual bool NoIterateAnimIndex()
    {
        return ((LastStepTime > (uint32_t)(g_Ticks - WALKING_DELAY)) && m_Steps.empty());
    }

    void UpdateAnimationInfo_ProcessSteps(uint8_t &dir, bool canChange = false);

    bool IsHuman() const override
    {
        return (
            IN_RANGE(Graphic, 0x0190, 0x0193) || /*h_male,h_female*/
            IN_RANGE(Graphic, 0x00B7, 0x00BA) || /*Savage_Male,Savage_Female*/
            IN_RANGE(Graphic, 0x025D, 0x0260) || /*Elf h_male1,Elf h_female1, dead..*/
            IN_RANGE(Graphic, 0x029A, 0x029B) || /*gargoyle_male, gargoyle_female*/
            IN_RANGE(Graphic, 0x02B6, 0x02B7) || /*dead gargoyle_male, gargoyle_female*/
            (Graphic == 0x03DB) ||               /**/
            (Graphic == 0x03DF) ||               /*character_blackthorn*/
            (Graphic == 0x03E2) ||               /*character_dupre*/
            (Graphic == 0x02E8) ||               /*h_male3*/
            (Graphic == 0x02E9) ||               /*h_female3*/
            (Graphic == 0x04E5) ||               /*blackthorn*/
            0);
    }

    inline bool IsGM() const { return Graphic == 0x03DB; } // GM body

    inline bool IsGargoyle() const
    {
        return g_Config.ClientVersion >= CV_7000 && IN_RANGE(Graphic, 0x029A, 0x029B);
    }

    inline bool IsDead() const
    {
        return (IN_RANGE(Graphic, 0x0192, 0x0193) || /*dead h_male, h_female*/
                IN_RANGE(Graphic, 0x025F, 0x0260) || /*dead elf h_male1, h_female1*/
                IN_RANGE(Graphic, 0x02B6, 0x02B7) || /*dead gargoyle_male, gargoyle_female*/
                0) ||
               m_Dead;
    }

    virtual CGameCharacter *GameCharacterPtr() override { return this; }
    virtual CGameItem *FindSecureTradeBox() override;
    void SetDead(bool &dead);
    void ClearStepOffsets();
};

#endif // !defined(XUO_MOD018_MATH_ONLY)
