// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

// Pure C++14 Floating Combat Text (FCT), per-serial hit-flash, and clamped
// micro-screen-shake manager (MOD-019). Zero ImGui or CrossUO header
// dependencies so it compiles cleanly under -UXUO_ASSISTANT and standalone L1 tests.

enum class CombatEventKind : uint8_t
{
    Damage = 0,
    Crit,
    Heal,
    Miss,
    Parry,
    Block,
    Dodge,
    Resist,
    Immune,
    Interrupt
};

struct StructuredCombatEvent
{
    uint32_t EventSeq = 0u;
    uint32_t SourceSerial = 0u;
    uint32_t TargetSerial = 0u;
    int32_t Amount = 0;
    uint8_t WireEventType = 0u; // ADR-002: 0=Damage,1=Heal,2=Crit,3=Resist,4=Miss,5=Block,6=Immune,7=Interrupt
    uint8_t WireElement = 0u;   // ADR-002: 0=Physical,1=Fire,2=Cold,3=Poison,4=Energy,5=Direct
    uint16_t Flags = 0u;        // ADR-002: bit0=petOwned, bit1=dot, bit2=overkill
};

enum class CombatDamageElement : uint8_t
{
    Physical = 0,
    Fire,
    Cold,
    Poison,
    Energy,
    Chaos,
    Direct
};

struct CombatTextColor
{
    uint8_t R = 255;
    uint8_t G = 255;
    uint8_t B = 255;
    uint8_t A = 255;
};

struct CombatTextEntry
{
    uint32_t TargetSerial = 0;
    int32_t Amount = 0;
    CombatEventKind Kind = CombatEventKind::Damage;
    CombatDamageElement Element = CombatDamageElement::Physical;
    bool IsIncomingPlayerHit = false;
    uint32_t StartTick = 0;
    uint32_t DurationMs = 1150;
    float AnchorWorldDrawX = 0.0f;
    float AnchorWorldDrawY = 0.0f;
    bool HasAnchorWorldDraw = false;
    float FanOffsetX = 0.0f;
    float FanOffsetY = 0.0f;
    float DriftHeightPx = 46.0f;
    char Label[32] = {};
};

struct CombatTextSample
{
    float OffsetX = 0.0f;
    float OffsetY = 0.0f;
    float Scale = 1.0f;
    float Alpha = 1.0f;
    bool Expired = false;
};

struct CombatHitFlashEntry
{
    uint32_t Serial = 0;
    uint32_t StartTick = 0;
    uint32_t DurationMs = 140;
    bool IsIncomingPlayerHit = false;
    float PeakIntensity = 1.0f;
};

struct CombatTextViewport
{
    float WinPosX = 0.0f;
    float WinPosY = 0.0f;
    float WinWidth = 0.0f;
    float WinHeight = 0.0f;
    float Scale = 1.0f;
    bool UseScaling = false;
    float CamFracX = 0.0f;
    float CamFracY = 0.0f;
};

class CCombatTextManager
{
public:
    static constexpr size_t kMaxEntries = 64;
    static constexpr size_t kMaxHitFlashes = 64;
    static constexpr size_t kCombatEventPayloadBytes = 20u;
    static constexpr uint16_t kCombatEventFlagsKnownMask = 0x0007u;
    static constexpr float kMaxMicroShakePx = 4.0f;
    static constexpr float kMinSlotSepX = 38.0f;
    static constexpr float kMinSlotSepY = 20.0f;

    CCombatTextManager() = default;

    // Clears all active combat text, hit-flashes, and shake state.
    // Pass resetProtocolRouting = false from UI shutdowns so negotiated
    // Wave 3C 0x08 routing is preserved across Modern HUD toggles.
    void Clear(bool resetProtocolRouting = true);

    // Explicit MOD-026 (0x08 CombatEvent) routing switch.
    // Default false in MOD-019 so baseline 0x0B / 0xBF 0x22 feed FCT.
    // When true, AddLegacyDamage() skips FCT emission so 0x08 is the sole FCT
    // source while DamageMeter_OnDamage / ItemCounters_OnDamage stay on 0x0B.
    void SetUseStructuredCombatEvents(bool enabled) { m_UseStructuredCombatEvents = enabled; }
    bool UseStructuredCombatEvents() const { return m_UseStructuredCombatEvents; }

    // Baseline 0x0B / 0xBF 0x22 hook.
    void AddLegacyDamage(
        uint32_t targetSerial,
        int32_t damage,
        bool isIncomingPlayerHit,
        uint32_t nowTicks,
        bool modernFctEnabled,
        bool microShakeEnabled,
        float anchorWorldDrawX = 0.0f,
        float anchorWorldDrawY = 0.0f,
        bool hasAnchor = false);

    // Rich combat event API (used internally and ready for MOD-026 0x08 CombatEvent).
    void AddCombatEvent(
        uint32_t targetSerial,
        int32_t amount,
        CombatEventKind kind,
        CombatDamageElement element,
        bool isIncomingPlayerHit,
        uint32_t nowTicks,
        bool modernFctEnabled,
        bool microShakeEnabled,
        float anchorWorldDrawX = 0.0f,
        float anchorWorldDrawY = 0.0f,
        bool hasAnchor = false);

    // Decodes a 20-byte big-endian ADR-002 0x08 CombatEvent payload.
    static bool DecodeCombatEventPayload(
        const uint8_t *payload,
        size_t payloadLen,
        StructuredCombatEvent &outEvent);

    static CombatEventKind MapWireEventType(uint8_t wireEventType);
    static CombatDamageElement MapWireElement(uint8_t wireElement);

    // Dispatches a decoded 0x08 CombatEvent into FCT / hit-flash / micro-shake.
    bool AddStructuredCombatEvent(
        const StructuredCombatEvent &evt,
        uint32_t playerSerial,
        uint32_t nowTicks,
        bool modernFctEnabled,
        bool microShakeEnabled,
        float anchorWorldDrawX = 0.0f,
        float anchorWorldDrawY = 0.0f,
        bool hasAnchor = false);

    // Per-serial target hit-flash trigger & query (AnimationManager::DrawCharacter).
    void TriggerHitFlash(
        uint32_t serial,
        uint32_t nowTicks,
        bool isIncomingPlayerHit,
        bool isCrit = false);

    // Returns intensity in [0, 1] and RGB flash tint in [0, 1].
    // Returns 0.0f when no active flash exists or modernFctEnabled is false.
    float GetHitFlashIntensity(
        uint32_t serial,
        uint32_t nowTicks,
        bool modernFctEnabled,
        float &outR,
        float &outG,
        float &outB,
        bool *outIsIncoming = nullptr) const;

    // Clamped micro-screen-shake (|dx| <= 4.0f, |dy| <= 4.0f).
    // Returns (0, 0) whenever microShakeEnabled is false.
    void TriggerMicroShake(uint32_t nowTicks, float trauma, bool microShakeEnabled);
    void GetShakeOffset(
        uint32_t nowTicks,
        bool microShakeEnabled,
        float &outDx,
        float &outDy) const;

    // Removes expired FCT entries and expired hit-flashes.
    void PruneExpired(uint32_t nowTicks);

    // Accessors for rendering and testing.
    size_t GetEntryCount() const { return m_EntryCount; }
    const CombatTextEntry &GetEntry(size_t index) const { return m_Entries[index]; }
    size_t GetHitFlashCount() const { return m_HitFlashCount; }

    // Frame viewport & anchor sync (written by GameScreen, read by ModernHudHost).
    void SetLastFrameViewport(const CombatTextViewport &vp)
    {
        m_LastFrameViewport = vp;
        m_HasLastFrameViewport = true;
    }
    bool HasLastFrameViewport() const { return m_HasLastFrameViewport; }
    const CombatTextViewport &GetLastFrameViewport() const { return m_LastFrameViewport; }
    void UpdateAnchorForSerial(uint32_t serial, float worldDrawX, float worldDrawY);

    // Pure math helpers (tested directly in L1).
    static CombatTextSample SampleEntry(const CombatTextEntry &entry, uint32_t nowTicks);
    static CombatTextColor ResolveColor(
        CombatEventKind kind,
        CombatDamageElement element,
        bool isIncomingPlayerHit);
    static void FormatLabel(
        CombatEventKind kind,
        int32_t amount,
        char *outBuf,
        size_t outBufSize);

    // Projects world draw-space coordinates (matching GameScreen DrawX/DrawY +
    // smooth camera frac + g_GlobalScale zoom) into logical screen pixels.
    static bool ProjectWorldDrawToScreen(
        float worldDrawX,
        float worldDrawY,
        const CombatTextViewport &vp,
        float &outScreenX,
        float &outScreenY);

    static bool IsInsideViewport(
        float screenX,
        float screenY,
        const CombatTextViewport &vp,
        float marginPx = 0.0f);

private:
    void AssignFanSlot(
        uint32_t targetSerial,
        uint32_t nowTicks,
        float &outFanX,
        float &outFanY) const;

    CombatTextEntry m_Entries[kMaxEntries];
    size_t m_EntryCount = 0;

    CombatHitFlashEntry m_HitFlashes[kMaxHitFlashes];
    size_t m_HitFlashCount = 0;

    uint32_t m_ShakeStartTick = 0;
    uint32_t m_ShakeDurationMs = 0;
    float m_ShakeTrauma = 0.0f;
    uint32_t m_ShakeSeed = 0;
    bool m_ShakeActive = false;

    bool m_UseStructuredCombatEvents = false;
    CombatTextViewport m_LastFrameViewport;
    bool m_HasLastFrameViewport = false;
};

extern CCombatTextManager g_CombatTextManager;
