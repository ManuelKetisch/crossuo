// SPDX-License-Identifier: AGPL-3.0-or-later

#include "CombatTextManager.h"

#include <cmath>
#include <cstdio>
#include <cstring>

CCombatTextManager g_CombatTextManager;

namespace {

constexpr uint32_t kNormalDurationMs = 1150u;
constexpr uint32_t kCritDurationMs = 1350u;
constexpr uint32_t kStatusDurationMs = 950u;
constexpr uint32_t kHitFlashNormalMs = 140u;
constexpr uint32_t kHitFlashHeavyMs = 180u;
constexpr uint32_t kMicroShakeDurationMs = 180u;
constexpr int32_t kHeavyHitDamageThreshold = 50;

inline uint16_t ReadU16BE(const uint8_t *src)
{
    return static_cast<uint16_t>(
        (static_cast<uint16_t>(src[0]) << 8) | static_cast<uint16_t>(src[1]));
}

inline uint32_t ReadU32BE(const uint8_t *src)
{
    return (static_cast<uint32_t>(src[0]) << 24) | (static_cast<uint32_t>(src[1]) << 16) |
           (static_cast<uint32_t>(src[2]) << 8) | static_cast<uint32_t>(src[3]);
}

inline int32_t ReadI32BE(const uint8_t *src)
{
    return static_cast<int32_t>(ReadU32BE(src));
}

inline float ClampFloat(float v, float lo, float hi)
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

inline bool IsElapsedExpired(uint32_t startTick, uint32_t durationMs, uint32_t nowTicks)
{
    if (durationMs == 0u)
    {
        return true;
    }
    const uint32_t elapsed = nowTicks - startTick;
    // Guard against large backwards jumps (wrap-safe threshold: 60 seconds).
    if (elapsed > 60000u)
    {
        return true;
    }
    return elapsed >= durationMs;
}

} // namespace

void CCombatTextManager::Clear(bool resetProtocolRouting)
{
    m_EntryCount = 0;
    m_HitFlashCount = 0;
    m_ShakeStartTick = 0;
    m_ShakeDurationMs = 0;
    m_ShakeTrauma = 0.0f;
    m_ShakeActive = false;
    if (resetProtocolRouting)
    {
        m_UseStructuredCombatEvents = false;
    }
    m_LastFrameViewport = CombatTextViewport{};
    m_HasLastFrameViewport = false;
}

void CCombatTextManager::UpdateAnchorForSerial(
    uint32_t serial,
    float worldDrawX,
    float worldDrawY)
{
    if (serial == 0u)
    {
        return;
    }
    for (size_t i = 0; i < m_EntryCount; ++i)
    {
        if (m_Entries[i].TargetSerial == serial)
        {
            m_Entries[i].AnchorWorldDrawX = worldDrawX;
            m_Entries[i].AnchorWorldDrawY = worldDrawY;
            m_Entries[i].HasAnchorWorldDraw = true;
        }
    }
}

void CCombatTextManager::AddLegacyDamage(
    uint32_t targetSerial,
    int32_t damage,
    bool isIncomingPlayerHit,
    uint32_t nowTicks,
    bool modernFctEnabled,
    bool microShakeEnabled,
    float anchorWorldDrawX,
    float anchorWorldDrawY,
    bool hasAnchor)
{
    if (m_UseStructuredCombatEvents)
    {
        return;
    }
    if (damage <= 0)
    {
        return;
    }

    AddCombatEvent(
        targetSerial,
        damage,
        CombatEventKind::Damage,
        CombatDamageElement::Physical,
        isIncomingPlayerHit,
        nowTicks,
        modernFctEnabled,
        microShakeEnabled,
        anchorWorldDrawX,
        anchorWorldDrawY,
        hasAnchor);
}

void CCombatTextManager::AddCombatEvent(
    uint32_t targetSerial,
    int32_t amount,
    CombatEventKind kind,
    CombatDamageElement element,
    bool isIncomingPlayerHit,
    uint32_t nowTicks,
    bool modernFctEnabled,
    bool microShakeEnabled,
    float anchorWorldDrawX,
    float anchorWorldDrawY,
    bool hasAnchor)
{
    PruneExpired(nowTicks);

    const bool isDamaging = (kind == CombatEventKind::Damage || kind == CombatEventKind::Crit);
    const bool isCrit = (kind == CombatEventKind::Crit);

    if (modernFctEnabled)
    {
        if (m_EntryCount >= kMaxEntries)
        {
            // Evict oldest entry to keep bounded memory.
            for (size_t i = 1; i < m_EntryCount; ++i)
            {
                m_Entries[i - 1] = m_Entries[i];
            }
            --m_EntryCount;
        }

        CombatTextEntry entry;
        entry.TargetSerial = targetSerial;
        entry.Amount = amount;
        entry.Kind = kind;
        entry.Element = element;
        entry.IsIncomingPlayerHit = isIncomingPlayerHit;
        entry.StartTick = nowTicks;
        if (isCrit)
        {
            entry.DurationMs = kCritDurationMs;
            entry.DriftHeightPx = 56.0f;
        }
        else if (kind == CombatEventKind::Miss || kind == CombatEventKind::Parry ||
                 kind == CombatEventKind::Block || kind == CombatEventKind::Dodge ||
                 kind == CombatEventKind::Resist || kind == CombatEventKind::Immune ||
                 kind == CombatEventKind::Interrupt)
        {
            entry.DurationMs = kStatusDurationMs;
            entry.DriftHeightPx = 38.0f;
        }
        else
        {
            entry.DurationMs = kNormalDurationMs;
            entry.DriftHeightPx = 46.0f;
        }

        entry.AnchorWorldDrawX = anchorWorldDrawX;
        entry.AnchorWorldDrawY = anchorWorldDrawY;
        entry.HasAnchorWorldDraw = hasAnchor;

        AssignFanSlot(targetSerial, nowTicks, entry.FanOffsetX, entry.FanOffsetY);
        FormatLabel(kind, amount, entry.Label, sizeof(entry.Label));

        m_Entries[m_EntryCount++] = entry;

        if (isDamaging && amount > 0 && targetSerial != 0u)
        {
            TriggerHitFlash(targetSerial, nowTicks, isIncomingPlayerHit, isCrit);
        }
    }

    if (microShakeEnabled && isDamaging && amount > 0)
    {
        float trauma = 0.0f;
        if (isIncomingPlayerHit)
        {
            trauma = isCrit ? 0.85f : (amount >= kHeavyHitDamageThreshold ? 0.70f : 0.45f);
        }
        else if (isCrit)
        {
            trauma = 0.55f;
        }
        else if (amount >= kHeavyHitDamageThreshold)
        {
            trauma = 0.30f;
        }

        if (trauma > 0.0f)
        {
            TriggerMicroShake(nowTicks, trauma, true);
        }
    }
}

bool CCombatTextManager::DecodeCombatEventPayload(
    const uint8_t *payload,
    size_t payloadLen,
    StructuredCombatEvent &outEvent)
{
    if (payload == nullptr || payloadLen != kCombatEventPayloadBytes)
    {
        return false;
    }

    outEvent.EventSeq = ReadU32BE(payload + 0);
    outEvent.SourceSerial = ReadU32BE(payload + 4);
    outEvent.TargetSerial = ReadU32BE(payload + 8);
    outEvent.Amount = ReadI32BE(payload + 12);
    outEvent.WireEventType = payload[16];
    outEvent.WireElement = payload[17];
    outEvent.Flags = static_cast<uint16_t>(ReadU16BE(payload + 18) & kCombatEventFlagsKnownMask);
    return true;
}

CombatEventKind CCombatTextManager::MapWireEventType(uint8_t wireEventType)
{
    switch (wireEventType)
    {
        case 0u:
            return CombatEventKind::Damage;
        case 1u:
            return CombatEventKind::Heal;
        case 2u:
            return CombatEventKind::Crit;
        case 3u:
            return CombatEventKind::Resist;
        case 4u:
            return CombatEventKind::Miss;
        case 5u:
            return CombatEventKind::Block;
        case 6u:
            return CombatEventKind::Immune;
        case 7u:
            return CombatEventKind::Interrupt;
        default:
            return CombatEventKind::Damage;
    }
}

CombatDamageElement CCombatTextManager::MapWireElement(uint8_t wireElement)
{
    switch (wireElement)
    {
        case 0u:
            return CombatDamageElement::Physical;
        case 1u:
            return CombatDamageElement::Fire;
        case 2u:
            return CombatDamageElement::Cold;
        case 3u:
            return CombatDamageElement::Poison;
        case 4u:
            return CombatDamageElement::Energy;
        case 5u:
            return CombatDamageElement::Direct;
        case 6u:
            return CombatDamageElement::Chaos;
        default:
            return CombatDamageElement::Physical;
    }
}

bool CCombatTextManager::AddStructuredCombatEvent(
    const StructuredCombatEvent &evt,
    uint32_t playerSerial,
    uint32_t nowTicks,
    bool modernFctEnabled,
    bool microShakeEnabled,
    float anchorWorldDrawX,
    float anchorWorldDrawY,
    bool hasAnchor)
{
    if (evt.TargetSerial == 0u)
    {
        return false;
    }

    const CombatEventKind kind = MapWireEventType(evt.WireEventType);
    const CombatDamageElement element = MapWireElement(evt.WireElement);

    if ((kind == CombatEventKind::Damage || kind == CombatEventKind::Crit ||
         kind == CombatEventKind::Heal) &&
        evt.Amount <= 0)
    {
        return false;
    }

    const bool isIncomingPlayerHit = (playerSerial != 0u && evt.TargetSerial == playerSerial);
    AddCombatEvent(
        evt.TargetSerial,
        evt.Amount,
        kind,
        element,
        isIncomingPlayerHit,
        nowTicks,
        modernFctEnabled,
        microShakeEnabled,
        anchorWorldDrawX,
        anchorWorldDrawY,
        hasAnchor);
    return true;
}

void CCombatTextManager::TriggerHitFlash(
    uint32_t serial,
    uint32_t nowTicks,
    bool isIncomingPlayerHit,
    bool isCrit)
{
    if (serial == 0u)
    {
        return;
    }

    const uint32_t duration = (isCrit || isIncomingPlayerHit) ? kHitFlashHeavyMs : kHitFlashNormalMs;
    const float peak = isCrit ? 1.0f : 0.85f;

    for (size_t i = 0; i < m_HitFlashCount; ++i)
    {
        if (m_HitFlashes[i].Serial == serial)
        {
            m_HitFlashes[i].StartTick = nowTicks;
            m_HitFlashes[i].DurationMs = duration;
            m_HitFlashes[i].IsIncomingPlayerHit = isIncomingPlayerHit;
            m_HitFlashes[i].PeakIntensity = peak;
            return;
        }
    }

    if (m_HitFlashCount >= kMaxHitFlashes)
    {
        for (size_t i = 1; i < m_HitFlashCount; ++i)
        {
            m_HitFlashes[i - 1] = m_HitFlashes[i];
        }
        --m_HitFlashCount;
    }

    CombatHitFlashEntry entry;
    entry.Serial = serial;
    entry.StartTick = nowTicks;
    entry.DurationMs = duration;
    entry.IsIncomingPlayerHit = isIncomingPlayerHit;
    entry.PeakIntensity = peak;
    m_HitFlashes[m_HitFlashCount++] = entry;
}

float CCombatTextManager::GetHitFlashIntensity(
    uint32_t serial,
    uint32_t nowTicks,
    bool modernFctEnabled,
    float &outR,
    float &outG,
    float &outB,
    bool *outIsIncoming) const
{
    outR = 0.0f;
    outG = 0.0f;
    outB = 0.0f;
    if (outIsIncoming != nullptr)
    {
        *outIsIncoming = false;
    }

    if (!modernFctEnabled || serial == 0u)
    {
        return 0.0f;
    }

    for (size_t i = 0; i < m_HitFlashCount; ++i)
    {
        const CombatHitFlashEntry &hf = m_HitFlashes[i];
        if (hf.Serial != serial)
        {
            continue;
        }
        if (IsElapsedExpired(hf.StartTick, hf.DurationMs, nowTicks))
        {
            return 0.0f;
        }

        const float t = ClampFloat(
            static_cast<float>(nowTicks - hf.StartTick) / static_cast<float>(hf.DurationMs),
            0.0f,
            1.0f);
        const float oneMinusT = 1.0f - t;
        const float intensity = ClampFloat(hf.PeakIntensity * oneMinusT * oneMinusT, 0.0f, 1.0f);

        if (hf.IsIncomingPlayerHit)
        {
            outR = 1.0f;
            outG = 0.22f;
            outB = 0.22f;
        }
        else
        {
            outR = 1.0f;
            outG = 0.96f;
            outB = 0.88f;
        }
        if (outIsIncoming != nullptr)
        {
            *outIsIncoming = hf.IsIncomingPlayerHit;
        }
        return intensity;
    }

    return 0.0f;
}

void CCombatTextManager::TriggerMicroShake(
    uint32_t nowTicks,
    float trauma,
    bool microShakeEnabled)
{
    if (!microShakeEnabled || trauma <= 0.0f)
    {
        return;
    }

    float currentRemaining = 0.0f;
    if (m_ShakeActive && !IsElapsedExpired(m_ShakeStartTick, m_ShakeDurationMs, nowTicks))
    {
        const float t = ClampFloat(
            static_cast<float>(nowTicks - m_ShakeStartTick) /
                static_cast<float>(m_ShakeDurationMs),
            0.0f,
            1.0f);
        currentRemaining = m_ShakeTrauma * (1.0f - t);
    }

    m_ShakeTrauma = ClampFloat(currentRemaining + trauma, 0.0f, 1.0f);
    m_ShakeStartTick = nowTicks;
    m_ShakeDurationMs = kMicroShakeDurationMs;
    ++m_ShakeSeed;
    m_ShakeActive = true;
}

void CCombatTextManager::GetShakeOffset(
    uint32_t nowTicks,
    bool microShakeEnabled,
    float &outDx,
    float &outDy) const
{
    outDx = 0.0f;
    outDy = 0.0f;

    if (!microShakeEnabled || !m_ShakeActive)
    {
        return;
    }
    if (IsElapsedExpired(m_ShakeStartTick, m_ShakeDurationMs, nowTicks))
    {
        return;
    }

    const float elapsed = static_cast<float>(nowTicks - m_ShakeStartTick);
    const float t = ClampFloat(elapsed / static_cast<float>(m_ShakeDurationMs), 0.0f, 1.0f);
    const float decay = (1.0f - t) * (1.0f - t);
    const float amp = ClampFloat(m_ShakeTrauma * kMaxMicroShakePx * decay, 0.0f, kMaxMicroShakePx);

    const float seedF = static_cast<float>(m_ShakeSeed & 0xFFu);
    const float angleX = elapsed * 0.095f + seedF * 1.73f;
    const float angleY = elapsed * 0.123f + seedF * 2.91f;

    outDx = ClampFloat(amp * std::sin(angleX), -kMaxMicroShakePx, kMaxMicroShakePx);
    outDy = ClampFloat(amp * std::cos(angleY), -kMaxMicroShakePx, kMaxMicroShakePx);

    if (std::fabs(outDx) < 0.01f && std::fabs(outDy) < 0.01f)
    {
        outDx = 0.0f;
        outDy = 0.0f;
    }
}

void CCombatTextManager::PruneExpired(uint32_t nowTicks)
{
    size_t writeIdx = 0;
    for (size_t i = 0; i < m_EntryCount; ++i)
    {
        if (!IsElapsedExpired(m_Entries[i].StartTick, m_Entries[i].DurationMs, nowTicks))
        {
            if (writeIdx != i)
            {
                m_Entries[writeIdx] = m_Entries[i];
            }
            ++writeIdx;
        }
    }
    m_EntryCount = writeIdx;

    size_t flashWrite = 0;
    for (size_t i = 0; i < m_HitFlashCount; ++i)
    {
        if (!IsElapsedExpired(m_HitFlashes[i].StartTick, m_HitFlashes[i].DurationMs, nowTicks))
        {
            if (flashWrite != i)
            {
                m_HitFlashes[flashWrite] = m_HitFlashes[i];
            }
            ++flashWrite;
        }
    }
    m_HitFlashCount = flashWrite;

    if (m_ShakeActive && IsElapsedExpired(m_ShakeStartTick, m_ShakeDurationMs, nowTicks))
    {
        m_ShakeActive = false;
        m_ShakeTrauma = 0.0f;
    }
}

CombatTextSample CCombatTextManager::SampleEntry(const CombatTextEntry &entry, uint32_t nowTicks)
{
    CombatTextSample out;
    if (IsElapsedExpired(entry.StartTick, entry.DurationMs, nowTicks))
    {
        out.Expired = true;
        out.Alpha = 0.0f;
        out.Scale = 1.0f;
        out.OffsetX = entry.FanOffsetX;
        out.OffsetY = entry.FanOffsetY - entry.DriftHeightPx;
        return out;
    }

    const float t = ClampFloat(
        static_cast<float>(nowTicks - entry.StartTick) / static_cast<float>(entry.DurationMs),
        0.0f,
        1.0f);

    // Quick pop-in scale curve: 1.45x -> 1.0x (1.75x -> 1.15x for crits).
    const bool isCrit = (entry.Kind == CombatEventKind::Crit);
    const float peakScale = isCrit ? 1.75f : 1.45f;
    const float restScale = isCrit ? 1.15f : 1.0f;
    constexpr float kPopPhase = 0.22f;
    if (t < kPopPhase)
    {
        const float u = t / kPopPhase;
        const float inv = 1.0f - u;
        const float ease = inv * inv * inv; // cubic ease-out from peak to rest
        out.Scale = restScale + (peakScale - restScale) * ease;
    }
    else
    {
        out.Scale = restScale;
    }

    // Smooth ease-out upward drift.
    const float driftFrac = 1.0f - (1.0f - t) * (1.0f - t);
    out.OffsetX = entry.FanOffsetX;
    out.OffsetY = entry.FanOffsetY - (entry.DriftHeightPx * driftFrac);

    // Hold opaque through early/mid life, then ease-out alpha fade.
    constexpr float kFadeStart = 0.62f;
    if (t <= kFadeStart)
    {
        out.Alpha = 1.0f;
    }
    else
    {
        const float u = ClampFloat((t - kFadeStart) / (1.0f - kFadeStart), 0.0f, 1.0f);
        const float inv = 1.0f - u;
        out.Alpha = inv * inv;
    }

    out.Expired = false;
    return out;
}

CombatTextColor CCombatTextManager::ResolveColor(
    CombatEventKind kind,
    CombatDamageElement element,
    bool isIncomingPlayerHit)
{
    if (kind == CombatEventKind::Heal)
    {
        return CombatTextColor{ 96, 236, 132, 255 };
    }
    if (kind == CombatEventKind::Miss)
    {
        return CombatTextColor{ 196, 204, 216, 255 };
    }
    if (kind == CombatEventKind::Parry || kind == CombatEventKind::Block ||
        kind == CombatEventKind::Dodge)
    {
        return CombatTextColor{ 226, 208, 152, 255 };
    }
    if (kind == CombatEventKind::Resist)
    {
        return CombatTextColor{ 168, 214, 255, 255 };
    }
    if (kind == CombatEventKind::Immune)
    {
        return CombatTextColor{ 210, 214, 224, 255 };
    }
    if (kind == CombatEventKind::Interrupt)
    {
        return CombatTextColor{ 255, 196, 92, 255 };
    }

    if (isIncomingPlayerHit)
    {
        if (kind == CombatEventKind::Crit)
        {
            return CombatTextColor{ 255, 64, 64, 255 };
        }
        return CombatTextColor{ 244, 82, 82, 255 };
    }

    if (kind == CombatEventKind::Crit)
    {
        return CombatTextColor{ 255, 216, 76, 255 };
    }

    switch (element)
    {
        case CombatDamageElement::Fire:
            return CombatTextColor{ 255, 148, 56, 255 };
        case CombatDamageElement::Cold:
            return CombatTextColor{ 126, 214, 255, 255 };
        case CombatDamageElement::Poison:
            return CombatTextColor{ 118, 232, 108, 255 };
        case CombatDamageElement::Energy:
            return CombatTextColor{ 196, 138, 255, 255 };
        case CombatDamageElement::Chaos:
            return CombatTextColor{ 240, 112, 224, 255 };
        case CombatDamageElement::Direct:
            return CombatTextColor{ 232, 238, 246, 255 };
        case CombatDamageElement::Physical:
        default:
            return CombatTextColor{ 252, 240, 206, 255 };
    }
}

void CCombatTextManager::FormatLabel(
    CombatEventKind kind,
    int32_t amount,
    char *outBuf,
    size_t outBufSize)
{
    if (outBuf == nullptr || outBufSize == 0u)
    {
        return;
    }

    switch (kind)
    {
        case CombatEventKind::Crit:
            std::snprintf(outBuf, outBufSize, "%d!", static_cast<int>(amount));
            break;
        case CombatEventKind::Heal:
            std::snprintf(outBuf, outBufSize, "+%d", static_cast<int>(amount));
            break;
        case CombatEventKind::Miss:
            std::snprintf(outBuf, outBufSize, "MISS");
            break;
        case CombatEventKind::Parry:
            std::snprintf(outBuf, outBufSize, "PARRY!");
            break;
        case CombatEventKind::Block:
            std::snprintf(outBuf, outBufSize, "BLOCK");
            break;
        case CombatEventKind::Dodge:
            std::snprintf(outBuf, outBufSize, "DODGE");
            break;
        case CombatEventKind::Resist:
            std::snprintf(outBuf, outBufSize, "RESIST");
            break;
        case CombatEventKind::Immune:
            std::snprintf(outBuf, outBufSize, "IMMUNE");
            break;
        case CombatEventKind::Interrupt:
            std::snprintf(outBuf, outBufSize, "INTERRUPT");
            break;
        case CombatEventKind::Damage:
        default:
            std::snprintf(outBuf, outBufSize, "%d", static_cast<int>(amount));
            break;
    }
}

bool CCombatTextManager::ProjectWorldDrawToScreen(
    float worldDrawX,
    float worldDrawY,
    const CombatTextViewport &vp,
    float &outScreenX,
    float &outScreenY)
{
    const float wx = worldDrawX + vp.CamFracX;
    const float wy = worldDrawY + vp.CamFracY;

    if (vp.UseScaling && vp.Scale != 1.0f && vp.WinWidth > 0.0f && vp.WinHeight > 0.0f)
    {
        const float left = vp.WinPosX + vp.WinWidth * (1.0f - vp.Scale);
        const float right = (vp.WinPosX + vp.WinWidth) * vp.Scale;
        const float top = vp.WinPosY + vp.WinHeight * (1.0f - vp.Scale);
        const float bottom = (vp.WinPosY + vp.WinHeight) * vp.Scale;
        const float spanX = right - left;
        const float spanY = bottom - top;
        if (spanX <= 1e-5f || spanY <= 1e-5f)
        {
            return false;
        }
        outScreenX = vp.WinPosX + (wx - left) * vp.WinWidth / spanX;
        outScreenY = vp.WinPosY + (wy - top) * vp.WinHeight / spanY;
        return true;
    }

    outScreenX = wx;
    outScreenY = wy;
    return true;
}

bool CCombatTextManager::IsInsideViewport(
    float screenX,
    float screenY,
    const CombatTextViewport &vp,
    float marginPx)
{
    if (vp.WinWidth <= 0.0f || vp.WinHeight <= 0.0f)
    {
        return false;
    }
    return screenX >= (vp.WinPosX - marginPx) &&
           screenX <= (vp.WinPosX + vp.WinWidth + marginPx) &&
           screenY >= (vp.WinPosY - marginPx) &&
           screenY <= (vp.WinPosY + vp.WinHeight + marginPx);
}

void CCombatTextManager::AssignFanSlot(
    uint32_t targetSerial,
    uint32_t nowTicks,
    float &outFanX,
    float &outFanY) const
{
    // Deterministic staggered horizontal fan + tiered rows:
    // Even rows: 0, -44, +44, -88, +88 (5 columns)
    // Odd rows:  -22, +22, -66, +66, -110, +110 (6 columns)
    // Row spacing: 24px vertically (>= kMinSlotSepY = 20px),
    // Column spacing: 44px horizontally (>= kMinSlotSepX = 38px).
    static const float kEvenRowX[] = { 0.0f, -44.0f, 44.0f, -88.0f, 88.0f };
    static const float kOddRowX[] = { -22.0f, 22.0f, -66.0f, 66.0f, -110.0f, 110.0f };
    constexpr float kRowStepY = 24.0f;
    constexpr int kMaxRows = 12;

    for (int row = 0; row < kMaxRows; ++row)
    {
        const bool oddRow = (row & 1) != 0;
        const float *cols = oddRow ? kOddRowX : kEvenRowX;
        const size_t colCount = oddRow ? (sizeof(kOddRowX) / sizeof(kOddRowX[0]))
                                       : (sizeof(kEvenRowX) / sizeof(kEvenRowX[0]));
        const float candY = -static_cast<float>(row) * kRowStepY;

        for (size_t c = 0; c < colCount; ++c)
        {
            const float candX = cols[c];
            bool overlaps = false;

            for (size_t i = 0; i < m_EntryCount; ++i)
            {
                const CombatTextEntry &existing = m_Entries[i];
                if (existing.TargetSerial != targetSerial)
                {
                    continue;
                }
                const CombatTextSample sample = SampleEntry(existing, nowTicks);
                if (sample.Expired)
                {
                    continue;
                }
                if (std::fabs(candX - sample.OffsetX) < kMinSlotSepX &&
                    std::fabs(candY - sample.OffsetY) < kMinSlotSepY)
                {
                    overlaps = true;
                    break;
                }
            }

            if (!overlaps)
            {
                outFanX = candX;
                outFanY = candY;
                return;
            }
        }
    }

    // Fallback beyond kMaxRows: stack cleanly above the highest row.
    outFanX = 0.0f;
    outFanY = -static_cast<float>(kMaxRows) * kRowStepY;
}
