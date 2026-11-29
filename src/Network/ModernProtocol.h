// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace ModernProtocol
{

// Canonical 0xF0 0xB0 wire envelope constants (ADR-002 Option A)
static constexpr uint8_t PacketId = 0xF0u;
static constexpr uint8_t SubcommandId = 0xB0u;
static constexpr size_t HeaderSize = 5u; // [0xF0][u16 len][0xB0][u8 op]
static constexpr uint16_t ProtocolVersion = 1u;
static constexpr uint8_t MinViewRange = 5u;
static constexpr uint8_t DefaultViewRange = 18u;
static constexpr uint8_t MaxDynamicViewRange = 28u;

// Asymmetric payload caps (ADR-002 §3.1, §4.4)
static constexpr size_t MaxInboundPayloadBytes = 4096u; // Server -> Client
static constexpr size_t MaxOutboundPayloadBytes = 512u; // Client -> Server

static constexpr size_t HelloPayloadBytes = 11u;   // u16 ver + u64 caps + u8 viewRange (len = 16)
static constexpr size_t WelcomePayloadBytes = 11u; // u16 ver + u64 caps + u8 viewRange (len = 16)
static constexpr size_t InventorySyncPayloadBytes = 4u; // u32 BE containerSerial (0 = full backpack tree)

// Canonical opcodes (ADR-002 §3.3)
static constexpr uint8_t Op_Hello = 0x01u;
static constexpr uint8_t Op_Welcome = 0x02u;
static constexpr uint8_t Op_CastBar = 0x03u;
static constexpr uint8_t Op_Cooldown = 0x04u;
static constexpr uint8_t Op_GroundTelegraph = 0x05u;
static constexpr uint8_t Op_StructuredItemTooltip = 0x06u;
static constexpr uint8_t Op_StashTabSync = 0x07u;
static constexpr uint8_t Op_CombatEvent = 0x08u;
static constexpr uint8_t Op_PetDirective = 0x09u;
static constexpr uint8_t Op_InstanceStatus = 0x0Au;
static constexpr uint8_t Op_InventorySync = 0x0Bu;
static constexpr uint8_t Op_Atlas = 0x0Cu;
static constexpr uint8_t Op_AtlasParty = 0x0Du;
static constexpr uint8_t Op_CompanionOrders = 0x0Eu;

// Negotiated capability bitmask (ADR-002 §3.2)
static constexpr uint64_t Cap_CastBar = 1ULL << 0;
static constexpr uint64_t Cap_Cooldown = 1ULL << 1;
static constexpr uint64_t Cap_GroundTelegraph = 1ULL << 2;
static constexpr uint64_t Cap_StructuredTooltip = 1ULL << 3;
static constexpr uint64_t Cap_StashTabs = 1ULL << 4;
static constexpr uint64_t Cap_CombatEvent = 1ULL << 5;
static constexpr uint64_t Cap_PetDirective = 1ULL << 6;
static constexpr uint64_t Cap_InstanceStatus = 1ULL << 7;
static constexpr uint64_t Cap_DynamicViewRange = 1ULL << 8;
static constexpr uint64_t Cap_SilentInventorySync = 1ULL << 9;

static constexpr uint64_t Cap_Atlas = 1ULL << 10;
static constexpr uint64_t Cap_AtlasFeatures = 1ULL << 11;
static constexpr uint64_t Cap_CompanionOrders = 1ULL << 12;

static constexpr uint64_t Cap_KnownMask = (Cap_CompanionOrders << 1) - 1;
static constexpr uint64_t Cap_ClientDefaultMask = Cap_KnownMask & ~Cap_DynamicViewRange;
static constexpr uint64_t Cap_ClientDynamicMask = Cap_KnownMask;

using HandlerId = uint32_t;
using SendFn = std::function<bool(const uint8_t *frameData, size_t frameLen)>;
using HandlerFn = std::function<void(uint8_t op, const uint8_t *payload, size_t payloadLen)>;

struct WelcomeInfo
{
    uint16_t NegotiatedProtoVer = 0u;
    uint64_t EnabledCapFlags = 0ULL;
    uint8_t MaxViewRange = DefaultViewRange;
};

struct CapsChangeInfo
{
    uint64_t PreviousCapFlags = 0ULL;
    uint64_t EnabledCapFlags = 0ULL;
    uint64_t RevokedCapFlags = 0ULL;
    uint8_t MaxViewRange = DefaultViewRange;
};

using WelcomeFn = std::function<void(const WelcomeInfo &info)>;
using CapsChangedFn = std::function<void(const CapsChangeInfo &info)>;

// Big-endian primitive codec helpers (zero UB, strict C++14)
uint16_t ReadU16BE(const uint8_t *src);
uint32_t ReadU32BE(const uint8_t *src);
uint64_t ReadU64BE(const uint8_t *src);
int16_t ReadI16BE(const uint8_t *src);
int32_t ReadI32BE(const uint8_t *src);

void WriteU16BE(uint8_t *dst, uint16_t value);
void WriteU32BE(uint8_t *dst, uint32_t value);
void WriteU64BE(uint8_t *dst, uint64_t value);
void WriteI16BE(uint8_t *dst, int16_t value);
void WriteI32BE(uint8_t *dst, int32_t value);

class Dispatcher
{
public:
    Dispatcher();

    void SetSendCallback(SendFn fn);

    // Multi-subscriber opcode handler registry (supports >= 2 listeners per op)
    HandlerId RegisterHandler(uint8_t op, HandlerFn fn);
    bool UnregisterHandler(uint8_t op, HandlerId id);

    // Initial handshake completion listener (fired once per session on first Welcome)
    HandlerId RegisterWelcomeHandler(WelcomeFn fn);
    bool UnregisterWelcomeHandler(HandlerId id);

    // Live server-initiated revocation listener (fired on subsequent revoke-only 0x02 Welcome)
    HandlerId RegisterCapsChangedHandler(CapsChangedFn fn);
    bool UnregisterCapsChangedHandler(HandlerId id);

    // Clears all registered handlers (for tests / shutdown)
    void ClearHandlers();

    // Encodes [0xF0][u16 len][0xB0][u8 op][payload] and delivers via injected SendFn
    bool SendFrame(uint8_t op, const uint8_t *payload, size_t payloadLen) const;

    // Sends 0x01 Hello once per session until Reset()
    bool SendHello(
        uint64_t requestedCapFlags = Cap_ClientDefaultMask,
        uint8_t requestedViewRange = DefaultViewRange);

    // Sends 0x0B InventorySync request (exact 9-byte frame: [0xF0][0x00 0x09][0xB0][0x0B][u32 BE containerSerial])
    // strictly if Cap_SilentInventorySync has been negotiated. containerSerial == 0 requests full backpack tree.
    bool SendInventorySyncRequest(uint32_t containerSerial = 0u) const;

    // Parses full [0xF0][u16 len][0xB0][u8 op][payload] wire frame
    bool HandlePacket(const uint8_t *data, size_t len);

    // Parses opcode + payload after outer [0xF0][u16 len][0xB0] header has been stripped
    bool HandleSubcommandPayload(uint8_t op, const uint8_t *payload, size_t payloadLen);

    // Resets session negotiation state on disconnect/reconnect while preserving handlers & SendFn
    void Reset();

    bool IsHelloSent() const { return m_HelloSent; }
    bool IsNegotiated() const { return m_Negotiated; }
    uint16_t NegotiatedProtoVer() const { return m_NegotiatedProtoVer; }
    uint64_t EnabledCapFlags() const { return m_EnabledCapFlags; }
    bool HasCap(uint64_t capBit) const
    {
        return m_Negotiated && capBit != 0ULL && ((m_EnabledCapFlags & capBit) == capBit);
    }
    uint8_t MaxViewRange() const { return m_MaxViewRange; }

private:
    struct HandlerEntry
    {
        HandlerId Id = 0u;
        HandlerFn Fn;
    };

    struct WelcomeEntry
    {
        HandlerId Id = 0u;
        WelcomeFn Fn;
    };

    struct CapsChangedEntry
    {
        HandlerId Id = 0u;
        CapsChangedFn Fn;
    };

    bool HandleWelcome(const uint8_t *payload, size_t payloadLen);

    SendFn m_SendFn;
    std::vector<HandlerEntry> m_Handlers[256];
    std::vector<WelcomeEntry> m_WelcomeHandlers;
    std::vector<CapsChangedEntry> m_CapsChangedHandlers;
    HandlerId m_NextHandlerId = 1u;

    bool m_HelloSent = false;
    bool m_Negotiated = false;
    uint16_t m_NegotiatedProtoVer = 0u;
    uint64_t m_RequestedCapFlags = 0ULL;
    uint64_t m_EnabledCapFlags = 0ULL;
    uint8_t m_MaxViewRange = DefaultViewRange;
};

// Process-wide default dispatcher and convenience wrappers for client modules
Dispatcher &DefaultDispatcher();

void SetSendCallback(SendFn fn);
HandlerId RegisterHandler(uint8_t op, HandlerFn fn);
bool UnregisterHandler(uint8_t op, HandlerId id);
HandlerId RegisterWelcomeHandler(WelcomeFn fn);
bool UnregisterWelcomeHandler(HandlerId id);
HandlerId RegisterCapsChangedHandler(CapsChangedFn fn);
bool UnregisterCapsChangedHandler(HandlerId id);
void ClearHandlers();
bool SendFrame(uint8_t op, const uint8_t *payload, size_t payloadLen);
bool SendHello(
    uint64_t requestedCapFlags = Cap_ClientDefaultMask,
    uint8_t requestedViewRange = DefaultViewRange);
bool SendInventorySyncRequest(uint32_t containerSerial = 0u);
bool HandlePacket(const uint8_t *data, size_t len);
bool HandleSubcommandPayload(uint8_t op, const uint8_t *payload, size_t payloadLen);
void Reset();
bool IsHelloSent();
bool IsNegotiated();
uint16_t NegotiatedProtoVer();
uint64_t EnabledCapFlags();
bool HasCap(uint64_t capBit);
uint8_t MaxViewRange();

} // namespace ModernProtocol
