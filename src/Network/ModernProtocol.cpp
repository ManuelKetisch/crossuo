// SPDX-License-Identifier: AGPL-3.0-or-later

#include "ModernProtocol.h"

#include <cstring>
#include <utility>

namespace ModernProtocol
{

namespace
{

template <typename EntryT>
bool IsHandlerRegistered(const std::vector<EntryT> &entries, HandlerId id)
{
    for (const auto &entry : entries)
    {
        if (entry.Id == id)
        {
            return true;
        }
    }
    return false;
}

} // namespace

uint16_t ReadU16BE(const uint8_t *src)
{
    return static_cast<uint16_t>(
        (static_cast<uint16_t>(src[0]) << 8) | static_cast<uint16_t>(src[1]));
}

uint32_t ReadU32BE(const uint8_t *src)
{
    return (static_cast<uint32_t>(src[0]) << 24) | (static_cast<uint32_t>(src[1]) << 16) |
           (static_cast<uint32_t>(src[2]) << 8) | static_cast<uint32_t>(src[3]);
}

uint64_t ReadU64BE(const uint8_t *src)
{
    return (static_cast<uint64_t>(src[0]) << 56) | (static_cast<uint64_t>(src[1]) << 48) |
           (static_cast<uint64_t>(src[2]) << 40) | (static_cast<uint64_t>(src[3]) << 32) |
           (static_cast<uint64_t>(src[4]) << 24) | (static_cast<uint64_t>(src[5]) << 16) |
           (static_cast<uint64_t>(src[6]) << 8) | static_cast<uint64_t>(src[7]);
}

int16_t ReadI16BE(const uint8_t *src)
{
    return static_cast<int16_t>(ReadU16BE(src));
}

int32_t ReadI32BE(const uint8_t *src)
{
    return static_cast<int32_t>(ReadU32BE(src));
}

void WriteU16BE(uint8_t *dst, uint16_t value)
{
    dst[0] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    dst[1] = static_cast<uint8_t>(value & 0xFFu);
}

void WriteU32BE(uint8_t *dst, uint32_t value)
{
    dst[0] = static_cast<uint8_t>((value >> 24) & 0xFFu);
    dst[1] = static_cast<uint8_t>((value >> 16) & 0xFFu);
    dst[2] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    dst[3] = static_cast<uint8_t>(value & 0xFFu);
}

void WriteU64BE(uint8_t *dst, uint64_t value)
{
    dst[0] = static_cast<uint8_t>((value >> 56) & 0xFFu);
    dst[1] = static_cast<uint8_t>((value >> 48) & 0xFFu);
    dst[2] = static_cast<uint8_t>((value >> 40) & 0xFFu);
    dst[3] = static_cast<uint8_t>((value >> 32) & 0xFFu);
    dst[4] = static_cast<uint8_t>((value >> 24) & 0xFFu);
    dst[5] = static_cast<uint8_t>((value >> 16) & 0xFFu);
    dst[6] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    dst[7] = static_cast<uint8_t>(value & 0xFFu);
}

void WriteI16BE(uint8_t *dst, int16_t value)
{
    WriteU16BE(dst, static_cast<uint16_t>(value));
}

void WriteI32BE(uint8_t *dst, int32_t value)
{
    WriteU32BE(dst, static_cast<uint32_t>(value));
}

Dispatcher::Dispatcher() = default;

void Dispatcher::SetSendCallback(SendFn fn)
{
    m_SendFn = std::move(fn);
}

HandlerId Dispatcher::RegisterHandler(uint8_t op, HandlerFn fn)
{
    if (!fn)
    {
        return 0u;
    }

    const HandlerId id = m_NextHandlerId++;
    HandlerEntry entry;
    entry.Id = id;
    entry.Fn = std::move(fn);
    m_Handlers[op].push_back(std::move(entry));
    return id;
}

bool Dispatcher::UnregisterHandler(uint8_t op, HandlerId id)
{
    if (id == 0u)
    {
        return false;
    }

    auto &list = m_Handlers[op];
    for (auto it = list.begin(); it != list.end(); ++it)
    {
        if (it->Id == id)
        {
            list.erase(it);
            return true;
        }
    }
    return false;
}

HandlerId Dispatcher::RegisterWelcomeHandler(WelcomeFn fn)
{
    if (!fn)
    {
        return 0u;
    }

    const HandlerId id = m_NextHandlerId++;
    WelcomeEntry entry;
    entry.Id = id;
    entry.Fn = std::move(fn);
    m_WelcomeHandlers.push_back(std::move(entry));
    return id;
}

bool Dispatcher::UnregisterWelcomeHandler(HandlerId id)
{
    if (id == 0u)
    {
        return false;
    }

    for (auto it = m_WelcomeHandlers.begin(); it != m_WelcomeHandlers.end(); ++it)
    {
        if (it->Id == id)
        {
            m_WelcomeHandlers.erase(it);
            return true;
        }
    }
    return false;
}

HandlerId Dispatcher::RegisterCapsChangedHandler(CapsChangedFn fn)
{
    if (!fn)
    {
        return 0u;
    }

    const HandlerId id = m_NextHandlerId++;
    CapsChangedEntry entry;
    entry.Id = id;
    entry.Fn = std::move(fn);
    m_CapsChangedHandlers.push_back(std::move(entry));
    return id;
}

bool Dispatcher::UnregisterCapsChangedHandler(HandlerId id)
{
    if (id == 0u)
    {
        return false;
    }

    for (auto it = m_CapsChangedHandlers.begin(); it != m_CapsChangedHandlers.end(); ++it)
    {
        if (it->Id == id)
        {
            m_CapsChangedHandlers.erase(it);
            return true;
        }
    }
    return false;
}

void Dispatcher::ClearHandlers()
{
    for (size_t i = 0; i < 256u; ++i)
    {
        m_Handlers[i].clear();
    }
    m_WelcomeHandlers.clear();
    m_CapsChangedHandlers.clear();
}

bool Dispatcher::SendFrame(uint8_t op, const uint8_t *payload, size_t payloadLen) const
{
    if (!m_SendFn)
    {
        return false;
    }
    if (payloadLen > MaxOutboundPayloadBytes)
    {
        return false;
    }
    if (payloadLen > 0u && payload == nullptr)
    {
        return false;
    }

    const size_t totalLen = HeaderSize + payloadLen;
    uint8_t frame[HeaderSize + MaxOutboundPayloadBytes];
    frame[0] = PacketId;
    WriteU16BE(frame + 1, static_cast<uint16_t>(totalLen));
    frame[3] = SubcommandId;
    frame[4] = op;
    if (payloadLen > 0u)
    {
        std::memcpy(frame + HeaderSize, payload, payloadLen);
    }

    return m_SendFn(frame, totalLen);
}

bool Dispatcher::SendHello(uint64_t requestedCapFlags, uint8_t requestedViewRange)
{
    if (m_HelloSent)
    {
        return false;
    }

    const uint64_t maskedCaps = requestedCapFlags & Cap_KnownMask;
    uint8_t payload[HelloPayloadBytes];
    WriteU16BE(payload + 0, ProtocolVersion);
    WriteU64BE(payload + 2, maskedCaps);
    payload[10] = requestedViewRange;

    if (!SendFrame(Op_Hello, payload, HelloPayloadBytes))
    {
        return false;
    }

    m_HelloSent = true;
    m_RequestedCapFlags = maskedCaps;
    return true;
}

bool Dispatcher::SendInventorySyncRequest(uint32_t containerSerial) const
{
    if (!HasCap(Cap_SilentInventorySync))
    {
        return false;
    }

    uint8_t payload[InventorySyncPayloadBytes];
    WriteU32BE(payload, containerSerial);
    return SendFrame(Op_InventorySync, payload, InventorySyncPayloadBytes);
}

bool Dispatcher::HandlePacket(const uint8_t *data, size_t len)
{
    if (data == nullptr || len < HeaderSize)
    {
        return false;
    }
    if (data[0] != PacketId || data[3] != SubcommandId)
    {
        return false;
    }

    const uint16_t declaredLen = ReadU16BE(data + 1);
    if (declaredLen < HeaderSize || static_cast<size_t>(declaredLen) != len)
    {
        return false;
    }

    const size_t payloadLen = len - HeaderSize;
    if (payloadLen > MaxInboundPayloadBytes)
    {
        return false;
    }

    const uint8_t op = data[4];
    const uint8_t *payload = (payloadLen > 0u) ? (data + HeaderSize) : nullptr;
    return HandleSubcommandPayload(op, payload, payloadLen);
}

bool Dispatcher::HandleSubcommandPayload(uint8_t op, const uint8_t *payload, size_t payloadLen)
{
    if (payloadLen > MaxInboundPayloadBytes)
    {
        return false;
    }
    if (payloadLen > 0u && payload == nullptr)
    {
        return false;
    }

    if (op == Op_Welcome)
    {
        if (!HandleWelcome(payload, payloadLen))
        {
            return false;
        }
    }

    if (!m_Handlers[op].empty())
    {
        // Snapshot list so handlers can safely register/unregister during dispatch,
        // and verify each entry is still registered before invoking it.
        const std::vector<HandlerEntry> snapshot = m_Handlers[op];
        for (const auto &entry : snapshot)
        {
            if (entry.Fn && IsHandlerRegistered(m_Handlers[op], entry.Id))
            {
                entry.Fn(op, payload, payloadLen);
            }
        }
    }

    return true;
}

bool Dispatcher::HandleWelcome(const uint8_t *payload, size_t payloadLen)
{
    if (payload == nullptr || payloadLen != WelcomePayloadBytes)
    {
        return false;
    }

    const uint16_t negotiatedProtoVer = ReadU16BE(payload + 0);
    const uint64_t serverCaps = ReadU64BE(payload + 2) & Cap_KnownMask;
    const uint8_t maxViewRange = payload[10];

    if (!m_Negotiated)
    {
        if (negotiatedProtoVer == 0u)
        {
            // Server signaled incompatibility; keep modern extensions disabled.
            m_Negotiated = false;
            m_NegotiatedProtoVer = 0u;
            m_EnabledCapFlags = 0ULL;
            m_MaxViewRange = DefaultViewRange;
            return true;
        }

        const uint64_t effectiveCaps = m_HelloSent ? (serverCaps & m_RequestedCapFlags) : serverCaps;
        uint8_t effectiveViewRange = (maxViewRange == 0u) ? DefaultViewRange : maxViewRange;
        if (effectiveViewRange < MinViewRange)
        {
            effectiveViewRange = MinViewRange;
        }
        if ((effectiveCaps & Cap_DynamicViewRange) != 0ULL)
        {
            if (effectiveViewRange > MaxDynamicViewRange)
            {
                effectiveViewRange = MaxDynamicViewRange;
            }
        }
        else if (effectiveViewRange > DefaultViewRange)
        {
            effectiveViewRange = DefaultViewRange;
        }

        m_Negotiated = true;
        m_NegotiatedProtoVer = negotiatedProtoVer;
        m_EnabledCapFlags = effectiveCaps;
        m_MaxViewRange = effectiveViewRange;

        WelcomeInfo info;
        info.NegotiatedProtoVer = m_NegotiatedProtoVer;
        info.EnabledCapFlags = m_EnabledCapFlags;
        info.MaxViewRange = m_MaxViewRange;

        const std::vector<WelcomeEntry> snapshot = m_WelcomeHandlers;
        for (const auto &entry : snapshot)
        {
            if (!m_Negotiated)
            {
                break;
            }
            if (entry.Fn && IsHandlerRegistered(m_WelcomeHandlers, entry.Id))
            {
                entry.Fn(info);
            }
        }
        return true;
    }

    // Subsequent 0x02 Welcome on an already-negotiated session is strictly revoke-only (ADR-002 §4.3).
    const uint64_t prevCaps = m_EnabledCapFlags;
    const uint8_t prevViewRange = m_MaxViewRange;
    const uint64_t nextCaps = (negotiatedProtoVer == 0u) ? 0ULL : (prevCaps & serverCaps);
    const uint64_t revokedCaps = prevCaps & ~nextCaps;

    uint8_t nextViewRange = (maxViewRange < prevViewRange) ? maxViewRange : prevViewRange;
    if (nextViewRange < MinViewRange)
    {
        nextViewRange = DefaultViewRange;
    }
    if ((nextCaps & Cap_DynamicViewRange) != 0ULL)
    {
        if (nextViewRange > MaxDynamicViewRange)
        {
            nextViewRange = MaxDynamicViewRange;
        }
    }
    else if (nextViewRange > DefaultViewRange)
    {
        nextViewRange = DefaultViewRange;
    }

    m_EnabledCapFlags = nextCaps;
    m_MaxViewRange = nextViewRange;

    if (nextCaps != prevCaps || nextViewRange != prevViewRange)
    {
        CapsChangeInfo change;
        change.PreviousCapFlags = prevCaps;
        change.EnabledCapFlags = nextCaps;
        change.RevokedCapFlags = revokedCaps;
        change.MaxViewRange = nextViewRange;

        const std::vector<CapsChangedEntry> snapshot = m_CapsChangedHandlers;
        for (const auto &entry : snapshot)
        {
            if (!m_Negotiated)
            {
                break;
            }
            if (entry.Fn && IsHandlerRegistered(m_CapsChangedHandlers, entry.Id))
            {
                entry.Fn(change);
            }
        }
    }

    return true;
}

void Dispatcher::Reset()
{
    const bool hadSession =
        m_Negotiated || (m_EnabledCapFlags != 0ULL) || (m_MaxViewRange != DefaultViewRange);
    const uint64_t prevCaps = m_EnabledCapFlags;
    const uint8_t prevViewRange = m_MaxViewRange;

    m_HelloSent = false;
    m_Negotiated = false;
    m_NegotiatedProtoVer = 0u;
    m_RequestedCapFlags = 0ULL;
    m_EnabledCapFlags = 0ULL;
    m_MaxViewRange = DefaultViewRange;

    if (hadSession && (prevCaps != 0ULL || prevViewRange != DefaultViewRange))
    {
        CapsChangeInfo change;
        change.PreviousCapFlags = prevCaps;
        change.EnabledCapFlags = 0ULL;
        change.RevokedCapFlags = prevCaps;
        change.MaxViewRange = DefaultViewRange;

        const std::vector<CapsChangedEntry> snapshot = m_CapsChangedHandlers;
        for (const auto &entry : snapshot)
        {
            if (entry.Fn && IsHandlerRegistered(m_CapsChangedHandlers, entry.Id))
            {
                entry.Fn(change);
            }
        }
    }
}

Dispatcher &DefaultDispatcher()
{
    static Dispatcher s_Default;
    return s_Default;
}

void SetSendCallback(SendFn fn)
{
    DefaultDispatcher().SetSendCallback(std::move(fn));
}

HandlerId RegisterHandler(uint8_t op, HandlerFn fn)
{
    return DefaultDispatcher().RegisterHandler(op, std::move(fn));
}

bool UnregisterHandler(uint8_t op, HandlerId id)
{
    return DefaultDispatcher().UnregisterHandler(op, id);
}

HandlerId RegisterWelcomeHandler(WelcomeFn fn)
{
    return DefaultDispatcher().RegisterWelcomeHandler(std::move(fn));
}

bool UnregisterWelcomeHandler(HandlerId id)
{
    return DefaultDispatcher().UnregisterWelcomeHandler(id);
}

HandlerId RegisterCapsChangedHandler(CapsChangedFn fn)
{
    return DefaultDispatcher().RegisterCapsChangedHandler(std::move(fn));
}

bool UnregisterCapsChangedHandler(HandlerId id)
{
    return DefaultDispatcher().UnregisterCapsChangedHandler(id);
}

void ClearHandlers()
{
    DefaultDispatcher().ClearHandlers();
}

bool SendFrame(uint8_t op, const uint8_t *payload, size_t payloadLen)
{
    return DefaultDispatcher().SendFrame(op, payload, payloadLen);
}

bool SendHello(uint64_t requestedCapFlags, uint8_t requestedViewRange)
{
    return DefaultDispatcher().SendHello(requestedCapFlags, requestedViewRange);
}

bool SendInventorySyncRequest(uint32_t containerSerial)
{
    return DefaultDispatcher().SendInventorySyncRequest(containerSerial);
}

bool HandlePacket(const uint8_t *data, size_t len)
{
    return DefaultDispatcher().HandlePacket(data, len);
}

bool HandleSubcommandPayload(uint8_t op, const uint8_t *payload, size_t payloadLen)
{
    return DefaultDispatcher().HandleSubcommandPayload(op, payload, payloadLen);
}

void Reset()
{
    DefaultDispatcher().Reset();
}

bool IsHelloSent()
{
    return DefaultDispatcher().IsHelloSent();
}

bool IsNegotiated()
{
    return DefaultDispatcher().IsNegotiated();
}

uint16_t NegotiatedProtoVer()
{
    return DefaultDispatcher().NegotiatedProtoVer();
}

uint64_t EnabledCapFlags()
{
    return DefaultDispatcher().EnabledCapFlags();
}

bool HasCap(uint64_t capBit)
{
    return DefaultDispatcher().HasCap(capBit);
}

uint8_t MaxViewRange()
{
    return DefaultDispatcher().MaxViewRange();
}

} // namespace ModernProtocol
