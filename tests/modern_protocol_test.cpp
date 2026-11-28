// SPDX-License-Identifier: AGPL-3.0-or-later

#include <cstdio>
#include <cstring>
#include <vector>

#include "Network/ModernProtocol.h"

namespace
{

int g_Failures = 0;

#define EXPECT_TRUE(cond)                                                                      \
    do                                                                                         \
    {                                                                                          \
        if (!(cond))                                                                           \
        {                                                                                      \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            ++g_Failures;                                                                      \
        }                                                                                      \
    } while (0)

bool BytesEqual(const std::vector<uint8_t> &actual, const uint8_t *expected, size_t expectedLen)
{
    return actual.size() == expectedLen &&
           (expectedLen == 0u || std::memcmp(actual.data(), expected, expectedLen) == 0);
}

void TestBigEndianHelpers()
{
    uint8_t buf[8] = {};

    ModernProtocol::WriteU16BE(buf, 0x1234u);
    EXPECT_TRUE(buf[0] == 0x12u && buf[1] == 0x34u);
    EXPECT_TRUE(ModernProtocol::ReadU16BE(buf) == 0x1234u);

    ModernProtocol::WriteI16BE(buf, static_cast<int16_t>(-1234));
    EXPECT_TRUE(ModernProtocol::ReadI16BE(buf) == -1234);

    ModernProtocol::WriteU32BE(buf, 0x12345678u);
    EXPECT_TRUE(buf[0] == 0x12u && buf[1] == 0x34u && buf[2] == 0x56u && buf[3] == 0x78u);
    EXPECT_TRUE(ModernProtocol::ReadU32BE(buf) == 0x12345678u);

    ModernProtocol::WriteI32BE(buf, -0x01020304);
    EXPECT_TRUE(ModernProtocol::ReadI32BE(buf) == -0x01020304);

    ModernProtocol::WriteU64BE(buf, 0x0123456789ABCDEFULL);
    EXPECT_TRUE(buf[0] == 0x01u && buf[7] == 0xEFu);
    EXPECT_TRUE(ModernProtocol::ReadU64BE(buf) == 0x0123456789ABCDEFULL);
}

void TestGoldenHelloAndSingleHandshake()
{
    ModernProtocol::Dispatcher proto;
    std::vector<std::vector<uint8_t>> sentFrames;
    proto.SetSendCallback([&sentFrames](const uint8_t *data, size_t len) -> bool {
        sentFrames.emplace_back(data, data + len);
        return true;
    });

    // Shared cross-fork golden vector: 0x01 Hello (protoVer=1, caps=0xFF, viewRange=18)
    const uint8_t expectedHello[16] = {
        0xF0u, 0x00u, 0x10u, 0xB0u, 0x01u, 0x00u, 0x01u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xFFu, 0x12u
    };

    // High reserved bits must be masked off automatically.
    EXPECT_TRUE(proto.SendHello(0xFFFF0000000000FFULL, 18u));
    EXPECT_TRUE(proto.IsHelloSent());
    EXPECT_TRUE(sentFrames.size() == 1u);
    EXPECT_TRUE(BytesEqual(sentFrames[0], expectedHello, sizeof(expectedHello)));

    // Single-handshake idempotency: second Hello before Reset() is rejected.
    EXPECT_TRUE(!proto.SendHello(0xFFULL, 18u));
    EXPECT_TRUE(sentFrames.size() == 1u);
}

void TestGoldenWelcomeAndRevokeOnlyWelcome()
{
    ModernProtocol::Dispatcher proto;

    int welcomeCount = 0;
    ModernProtocol::WelcomeInfo lastWelcome;
    proto.RegisterWelcomeHandler([&](const ModernProtocol::WelcomeInfo &info) {
        ++welcomeCount;
        lastWelcome = info;
    });

    int capsChangedCount = 0;
    ModernProtocol::CapsChangeInfo lastChange;
    proto.RegisterCapsChangedHandler([&](const ModernProtocol::CapsChangeInfo &change) {
        ++capsChangedCount;
        lastChange = change;
    });

    // Shared cross-fork golden vector: 0x02 Welcome (protoVer=1, caps=0xFF, viewRange=18)
    const uint8_t welcomeFull[16] = {
        0xF0u, 0x00u, 0x10u, 0xB0u, 0x02u, 0x00u, 0x01u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xFFu, 0x12u
    };

    EXPECT_TRUE(proto.HandlePacket(welcomeFull, sizeof(welcomeFull)));
    EXPECT_TRUE(proto.IsNegotiated());
    EXPECT_TRUE(proto.NegotiatedProtoVer() == 1u);
    EXPECT_TRUE(proto.EnabledCapFlags() == 0xFFULL);
    EXPECT_TRUE(proto.HasCap(ModernProtocol::Cap_CastBar));
    EXPECT_TRUE(proto.HasCap(ModernProtocol::Cap_InstanceStatus));
    EXPECT_TRUE(!proto.HasCap(ModernProtocol::Cap_DynamicViewRange));
    EXPECT_TRUE(!proto.HasCap(0ULL));
    EXPECT_TRUE(proto.MaxViewRange() == 18u);
    EXPECT_TRUE(welcomeCount == 1);
    EXPECT_TRUE(lastWelcome.NegotiatedProtoVer == 1u);
    EXPECT_TRUE(lastWelcome.EnabledCapFlags == 0xFFULL);
    EXPECT_TRUE(lastWelcome.MaxViewRange == 18u);
    EXPECT_TRUE(capsChangedCount == 0);

    // Partial revocation: keep only bits 0..1, attempt to expand bit 8 (must NOT expand!)
    uint8_t revokePartial[16] = {
        0xF0u, 0x00u, 0x10u, 0xB0u, 0x02u, 0x00u, 0x01u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x01u, 0x03u, 0x12u
    };
    EXPECT_TRUE(proto.HandlePacket(revokePartial, sizeof(revokePartial)));
    EXPECT_TRUE(welcomeCount == 1); // Initial Welcome handler must NOT re-fire
    EXPECT_TRUE(capsChangedCount == 1);
    EXPECT_TRUE(proto.EnabledCapFlags() == 0x03ULL);
    EXPECT_TRUE(lastChange.PreviousCapFlags == 0xFFULL);
    EXPECT_TRUE(lastChange.EnabledCapFlags == 0x03ULL);
    EXPECT_TRUE(lastChange.RevokedCapFlags == 0xFCULL);
    EXPECT_TRUE(!proto.HasCap(ModernProtocol::Cap_DynamicViewRange));

    // Shared cross-fork golden vector: revoke-only 0x02 Welcome (protoVer=1, caps=0x00, viewRange=18)
    const uint8_t revokeAll[16] = {
        0xF0u, 0x00u, 0x10u, 0xB0u, 0x02u, 0x00u, 0x01u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x12u
    };
    EXPECT_TRUE(proto.HandlePacket(revokeAll, sizeof(revokeAll)));
    EXPECT_TRUE(welcomeCount == 1); // Initial Welcome handler still must NOT re-fire
    EXPECT_TRUE(capsChangedCount == 2);
    EXPECT_TRUE(proto.IsNegotiated());
    EXPECT_TRUE(proto.EnabledCapFlags() == 0ULL);
    EXPECT_TRUE(!proto.HasCap(ModernProtocol::Cap_CastBar));
    EXPECT_TRUE(!proto.HasCap(0ULL));
    EXPECT_TRUE(lastChange.PreviousCapFlags == 0x03ULL);
    EXPECT_TRUE(lastChange.EnabledCapFlags == 0ULL);
    EXPECT_TRUE(lastChange.RevokedCapFlags == 0x03ULL);
}

void TestMultiSubscriberDispatchAndUnsubscribe()
{
    ModernProtocol::Dispatcher proto;

    int actionBarCalls = 0;
    int bossBarCalls = 0;
    uint32_t lastSerialA = 0u;
    uint32_t lastSerialB = 0u;

    const ModernProtocol::HandlerId idA = proto.RegisterHandler(
        ModernProtocol::Op_CastBar,
        [&](uint8_t op, const uint8_t *payload, size_t payloadLen) {
            if (op == ModernProtocol::Op_CastBar && payloadLen == 4u)
            {
                ++actionBarCalls;
                lastSerialA = ModernProtocol::ReadU32BE(payload);
            }
        });

    const ModernProtocol::HandlerId idB = proto.RegisterHandler(
        ModernProtocol::Op_CastBar,
        [&](uint8_t op, const uint8_t *payload, size_t payloadLen) {
            if (op == ModernProtocol::Op_CastBar && payloadLen == 4u)
            {
                ++bossBarCalls;
                lastSerialB = ModernProtocol::ReadU32BE(payload);
            }
        });

    EXPECT_TRUE(idA != 0u && idB != 0u && idA != idB);

    // Envelope: len = 5 + 4 = 9 (0x0009), op = 0x03, payload = 0x11223344
    const uint8_t frame[9] = { 0xF0u, 0x00u, 0x09u, 0xB0u, 0x03u, 0x11u, 0x22u, 0x33u, 0x44u };
    EXPECT_TRUE(proto.HandlePacket(frame, sizeof(frame)));
    EXPECT_TRUE(actionBarCalls == 1 && bossBarCalls == 1);
    EXPECT_TRUE(lastSerialA == 0x11223344u && lastSerialB == 0x11223344u);

    // Companion HandleSubcommandPayload path
    const uint8_t subPayload[4] = { 0x55u, 0x66u, 0x77u, 0x88u };
    EXPECT_TRUE(proto.HandleSubcommandPayload(ModernProtocol::Op_CastBar, subPayload, 4u));
    EXPECT_TRUE(actionBarCalls == 2 && bossBarCalls == 2);
    EXPECT_TRUE(lastSerialA == 0x55667788u && lastSerialB == 0x55667788u);

    // Unsubscribe first listener; second still fires.
    EXPECT_TRUE(proto.UnregisterHandler(ModernProtocol::Op_CastBar, idA));
    EXPECT_TRUE(!proto.UnregisterHandler(ModernProtocol::Op_CastBar, idA));
    EXPECT_TRUE(proto.HandlePacket(frame, sizeof(frame)));
    EXPECT_TRUE(actionBarCalls == 2 && bossBarCalls == 3);
}

void TestFramingBoundsUnknownOpsAndErrors()
{
    ModernProtocol::Dispatcher proto;
    std::vector<uint8_t> lastSent;
    proto.SetSendCallback([&lastSent](const uint8_t *data, size_t len) -> bool {
        lastSent.assign(data, data + len);
        return true;
    });

    // SendFrame len = 5 + payloadBytes check
    const uint8_t outPayload[4] = { 0xDEu, 0xADu, 0xBEu, 0xEFu };
    EXPECT_TRUE(proto.SendFrame(ModernProtocol::Op_StructuredItemTooltip, outPayload, 4u));
    const uint8_t expectedOut[9] = {
        0xF0u, 0x00u, 0x09u, 0xB0u, 0x06u, 0xDEu, 0xADu, 0xBEu, 0xEFu
    };
    EXPECT_TRUE(BytesEqual(lastSent, expectedOut, sizeof(expectedOut)));

    // Outbound > 512 B rejected
    std::vector<uint8_t> tooBigOut(ModernProtocol::MaxOutboundPayloadBytes + 1u, 0xABu);
    EXPECT_TRUE(!proto.SendFrame(ModernProtocol::Op_StashTabSync, tooBigOut.data(), tooBigOut.size()));

    // Outbound == 512 B accepted
    std::vector<uint8_t> exactMaxOut(ModernProtocol::MaxOutboundPayloadBytes, 0xCDu);
    EXPECT_TRUE(proto.SendFrame(ModernProtocol::Op_StashTabSync, exactMaxOut.data(), exactMaxOut.size()));
    EXPECT_TRUE(lastSent.size() == ModernProtocol::HeaderSize + ModernProtocol::MaxOutboundPayloadBytes);
    EXPECT_TRUE(ModernProtocol::ReadU16BE(lastSent.data() + 1) == 517u);

    // Null / short / wrong header / mismatched length / truncated Welcome rejected
    EXPECT_TRUE(!proto.HandlePacket(nullptr, 16u));
    const uint8_t tooShort[4] = { 0xF0u, 0x00u, 0x04u, 0xB0u };
    EXPECT_TRUE(!proto.HandlePacket(tooShort, sizeof(tooShort)));

    const uint8_t wrongPacketId[5] = { 0xF1u, 0x00u, 0x05u, 0xB0u, 0x03u };
    EXPECT_TRUE(!proto.HandlePacket(wrongPacketId, sizeof(wrongPacketId)));

    const uint8_t wrongSubcmd[5] = { 0xF0u, 0x00u, 0x05u, 0xFEu, 0x03u };
    EXPECT_TRUE(!proto.HandlePacket(wrongSubcmd, sizeof(wrongSubcmd)));

    const uint8_t mismatchedLen[6] = { 0xF0u, 0x00u, 0x10u, 0xB0u, 0x03u, 0x00u };
    EXPECT_TRUE(!proto.HandlePacket(mismatchedLen, sizeof(mismatchedLen)));

    const uint8_t truncatedWelcome[10] = {
        0xF0u, 0x00u, 0x0Au, 0xB0u, 0x02u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u
    };
    EXPECT_TRUE(!proto.HandlePacket(truncatedWelcome, sizeof(truncatedWelcome)));

    // Inbound > 4096 B rejected
    std::vector<uint8_t> tooBigIn(ModernProtocol::HeaderSize + ModernProtocol::MaxInboundPayloadBytes + 1u, 0u);
    tooBigIn[0] = 0xF0u;
    ModernProtocol::WriteU16BE(tooBigIn.data() + 1, static_cast<uint16_t>(tooBigIn.size()));
    tooBigIn[3] = 0xB0u;
    tooBigIn[4] = ModernProtocol::Op_StructuredItemTooltip;
    EXPECT_TRUE(!proto.HandlePacket(tooBigIn.data(), tooBigIn.size()));
    EXPECT_TRUE(!proto.HandleSubcommandPayload(
        ModernProtocol::Op_StructuredItemTooltip,
        tooBigIn.data() + ModernProtocol::HeaderSize,
        ModernProtocol::MaxInboundPayloadBytes + 1u));

    // Unknown opcode safely ignored without error
    const uint8_t unknownOp[7] = { 0xF0u, 0x00u, 0x07u, 0xB0u, 0xEEu, 0x12u, 0x34u };
    EXPECT_TRUE(proto.HandlePacket(unknownOp, sizeof(unknownOp)));

    // Incompatible Welcome (protoVer == 0) disables modern extensions cleanly
    const uint8_t incompatWelcome[16] = {
        0xF0u, 0x00u, 0x10u, 0xB0u, 0x02u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xFFu, 0x12u
    };
    EXPECT_TRUE(proto.HandlePacket(incompatWelcome, sizeof(incompatWelcome)));
    EXPECT_TRUE(!proto.IsNegotiated());
    EXPECT_TRUE(proto.EnabledCapFlags() == 0ULL);
}

void TestResetPreservesHandlersAcrossReconnect()
{
    ModernProtocol::Dispatcher proto;
    int sendCount = 0;
    proto.SetSendCallback([&sendCount](const uint8_t *, size_t) -> bool {
        ++sendCount;
        return true;
    });

    int opHits = 0;
    int welcomeHits = 0;
    proto.RegisterHandler(ModernProtocol::Op_Cooldown, [&](uint8_t, const uint8_t *, size_t) {
        ++opHits;
    });
    proto.RegisterWelcomeHandler([&](const ModernProtocol::WelcomeInfo &) {
        ++welcomeHits;
    });

    const uint8_t welcome[16] = {
        0xF0u, 0x00u, 0x10u, 0xB0u, 0x02u, 0x00u, 0x01u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xFFu, 0x12u
    };

    EXPECT_TRUE(proto.SendHello());
    EXPECT_TRUE(proto.HandlePacket(welcome, sizeof(welcome)));
    EXPECT_TRUE(proto.IsNegotiated());
    EXPECT_TRUE(proto.HasCap(ModernProtocol::Cap_Cooldown));
    EXPECT_TRUE(welcomeHits == 1);

    // Disconnect reset clears session state but preserves handlers and send callback.
    proto.Reset();
    EXPECT_TRUE(!proto.IsHelloSent());
    EXPECT_TRUE(!proto.IsNegotiated());
    EXPECT_TRUE(proto.NegotiatedProtoVer() == 0u);
    EXPECT_TRUE(proto.EnabledCapFlags() == 0ULL);
    EXPECT_TRUE(!proto.HasCap(ModernProtocol::Cap_Cooldown));
    EXPECT_TRUE(proto.MaxViewRange() == ModernProtocol::DefaultViewRange);

    // Reconnect: Hello can be sent again and handlers still fire.
    EXPECT_TRUE(proto.SendHello());
    EXPECT_TRUE(sendCount == 2);
    EXPECT_TRUE(proto.HandlePacket(welcome, sizeof(welcome)));
    EXPECT_TRUE(welcomeHits == 2);

    const uint8_t cooldownFrame[5] = { 0xF0u, 0x00u, 0x05u, 0xB0u, 0x04u };
    EXPECT_TRUE(proto.HandlePacket(cooldownFrame, sizeof(cooldownFrame)));
    EXPECT_TRUE(opHits == 1);

    // ClearHandlers removes listeners.
    proto.ClearHandlers();
    EXPECT_TRUE(proto.HandlePacket(cooldownFrame, sizeof(cooldownFrame)));
    EXPECT_TRUE(opHits == 1);
}

void TestDefaultDispatcherConvenienceApi()
{
    ModernProtocol::Reset();
    ModernProtocol::ClearHandlers();

    int sent = 0;
    ModernProtocol::SetSendCallback([&sent](const uint8_t *, size_t len) -> bool {
        if (len == 16u)
        {
            ++sent;
            return true;
        }
        return false;
    });

    EXPECT_TRUE(ModernProtocol::SendHello());
    EXPECT_TRUE(sent == 1);
    EXPECT_TRUE(ModernProtocol::IsHelloSent());

    ModernProtocol::Reset();
    ModernProtocol::ClearHandlers();
    ModernProtocol::SetSendCallback(ModernProtocol::SendFn());
}

void TestWelcomeIntersectsRequestedCaps()
{
    ModernProtocol::Dispatcher proto;
    proto.SetSendCallback([](const uint8_t *, size_t) -> bool { return true; });

    EXPECT_TRUE(proto.SendHello(ModernProtocol::Cap_ClientDefaultMask, 18u));

    // Server attempts to grant unrequested bit 8 (Cap_DynamicViewRange) + viewRange=24.
    const uint8_t overbroadWelcome[16] = {
        0xF0u, 0x00u, 0x10u, 0xB0u, 0x02u, 0x00u, 0x01u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x01u, 0xFFu, 0x18u
    };
    EXPECT_TRUE(proto.HandlePacket(overbroadWelcome, sizeof(overbroadWelcome)));
    EXPECT_TRUE(proto.IsNegotiated());
    EXPECT_TRUE(proto.EnabledCapFlags() == 0xFFULL);
    EXPECT_TRUE(!proto.HasCap(ModernProtocol::Cap_DynamicViewRange));
    EXPECT_TRUE(proto.MaxViewRange() == ModernProtocol::DefaultViewRange);
}

void TestReentrantUnregisterAndResetDuringDispatch()
{
    ModernProtocol::Dispatcher proto;

    // 1. Self-unregister and cross-unregister during opcode dispatch.
    int hitsA = 0;
    int hitsB = 0;
    int hitsC = 0;
    ModernProtocol::HandlerId idA = 0u;
    ModernProtocol::HandlerId idB = 0u;

    idA = proto.RegisterHandler(ModernProtocol::Op_CastBar, [&](uint8_t, const uint8_t *, size_t) {
        ++hitsA;
        proto.UnregisterHandler(ModernProtocol::Op_CastBar, idA); // self-unregister
        proto.UnregisterHandler(ModernProtocol::Op_CastBar, idB); // cross-unregister B before it runs
    });
    idB = proto.RegisterHandler(ModernProtocol::Op_CastBar, [&](uint8_t, const uint8_t *, size_t) {
        ++hitsB;
    });
    proto.RegisterHandler(ModernProtocol::Op_CastBar, [&](uint8_t, const uint8_t *, size_t) {
        ++hitsC;
    });

    const uint8_t castFrame[5] = { 0xF0u, 0x00u, 0x05u, 0xB0u, ModernProtocol::Op_CastBar };
    EXPECT_TRUE(proto.HandlePacket(castFrame, sizeof(castFrame)));
    EXPECT_TRUE(hitsA == 1 && hitsB == 0 && hitsC == 1);

    // Second dispatch: only C remains registered.
    EXPECT_TRUE(proto.HandlePacket(castFrame, sizeof(castFrame)));
    EXPECT_TRUE(hitsA == 1 && hitsB == 0 && hitsC == 2);

    // 2. Reset() inside a WelcomeHandler stops subsequent WelcomeHandlers from firing.
    int welcomeA = 0;
    int welcomeB = 0;
    proto.RegisterWelcomeHandler([&](const ModernProtocol::WelcomeInfo &) {
        ++welcomeA;
        proto.Reset();
    });
    proto.RegisterWelcomeHandler([&](const ModernProtocol::WelcomeInfo &) {
        ++welcomeB;
    });

    const uint8_t welcome[16] = {
        0xF0u, 0x00u, 0x10u, 0xB0u, 0x02u, 0x00u, 0x01u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xFFu, 0x12u
    };
    EXPECT_TRUE(proto.HandlePacket(welcome, sizeof(welcome)));
    EXPECT_TRUE(welcomeA == 1 && welcomeB == 0);
    EXPECT_TRUE(!proto.IsNegotiated());
}

void TestDynamicViewRangeWelcomeClampRevocationAndReset()
{
    ModernProtocol::Dispatcher proto;
    std::vector<std::vector<uint8_t>> sentFrames;
    proto.SetSendCallback([&sentFrames](const uint8_t *data, size_t len) -> bool {
        sentFrames.emplace_back(data, data + len);
        return true;
    });

    int capsChangedCount = 0;
    ModernProtocol::CapsChangeInfo lastChange;
    proto.RegisterCapsChangedHandler([&](const ModernProtocol::CapsChangeInfo &change) {
        ++capsChangedCount;
        lastChange = change;
    });

    // 1. Hello requesting Cap_ClientDynamicMask (0x7FF) + 26 tiles -> Welcome grants 26 tiles.
    EXPECT_TRUE(proto.SendHello(ModernProtocol::Cap_ClientDynamicMask, 26u));
    const uint8_t expectedHello[16] = {
        0xF0u, 0x00u, 0x10u, 0xB0u, 0x01u, 0x00u, 0x01u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x07u, 0xFFu, 0x1Au
    };
    EXPECT_TRUE(sentFrames.size() == 1u);
    EXPECT_TRUE(BytesEqual(sentFrames[0], expectedHello, sizeof(expectedHello)));

    // Oversized server Welcome (40 tiles) clamps cleanly to MaxDynamicViewRange (28).
    const uint8_t welcomeOversized[16] = {
        0xF0u, 0x00u, 0x10u, 0xB0u, 0x02u, 0x00u, 0x01u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x07u, 0xFFu, 0x28u
    };
    EXPECT_TRUE(proto.HandlePacket(welcomeOversized, sizeof(welcomeOversized)));
    EXPECT_TRUE(proto.IsNegotiated());
    EXPECT_TRUE(proto.HasCap(ModernProtocol::Cap_DynamicViewRange));
    EXPECT_TRUE(proto.HasCap(ModernProtocol::Cap_SilentInventorySync));
    EXPECT_TRUE(proto.MaxViewRange() == ModernProtocol::MaxDynamicViewRange);
    EXPECT_TRUE(capsChangedCount == 0);

    // 2. Mid-session revocation of Cap_DynamicViewRange clamps MaxViewRange back to 18 and notifies listeners.
    const uint8_t revokeDynamic[16] = {
        0xF0u, 0x00u, 0x10u, 0xB0u, 0x02u, 0x00u, 0x01u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x06u, 0xFFu, 0x1Cu
    };
    EXPECT_TRUE(proto.HandlePacket(revokeDynamic, sizeof(revokeDynamic)));
    EXPECT_TRUE(!proto.HasCap(ModernProtocol::Cap_DynamicViewRange));
    EXPECT_TRUE(proto.HasCap(ModernProtocol::Cap_SilentInventorySync));
    EXPECT_TRUE(proto.MaxViewRange() == ModernProtocol::DefaultViewRange);
    EXPECT_TRUE(capsChangedCount == 1);
    EXPECT_TRUE(lastChange.RevokedCapFlags == ModernProtocol::Cap_DynamicViewRange);
    EXPECT_TRUE(lastChange.MaxViewRange == ModernProtocol::DefaultViewRange);

    // 3. Socket-drop Reset() on an active dynamic session resets state and fires CapsChanged(0, 18).
    proto.Reset();
    EXPECT_TRUE(capsChangedCount == 2);
    EXPECT_TRUE(lastChange.EnabledCapFlags == 0ULL);
    EXPECT_TRUE(lastChange.MaxViewRange == ModernProtocol::DefaultViewRange);

    EXPECT_TRUE(proto.SendHello(ModernProtocol::Cap_ClientDynamicMask, 26u));
    const uint8_t welcome26[16] = {
        0xF0u, 0x00u, 0x10u, 0xB0u, 0x02u, 0x00u, 0x01u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x07u, 0xFFu, 0x1Au
    };
    EXPECT_TRUE(proto.HandlePacket(welcome26, sizeof(welcome26)));
    EXPECT_TRUE(proto.HasCap(ModernProtocol::Cap_DynamicViewRange));
    EXPECT_TRUE(proto.HasCap(ModernProtocol::Cap_SilentInventorySync));
    EXPECT_TRUE(proto.MaxViewRange() == 26u);

    proto.Reset();
    EXPECT_TRUE(!proto.IsNegotiated());
    EXPECT_TRUE(!proto.HasCap(ModernProtocol::Cap_DynamicViewRange));
    EXPECT_TRUE(!proto.HasCap(ModernProtocol::Cap_SilentInventorySync));
    EXPECT_TRUE(proto.MaxViewRange() == ModernProtocol::DefaultViewRange);
    EXPECT_TRUE(capsChangedCount == 3);
    EXPECT_TRUE(lastChange.PreviousCapFlags == ModernProtocol::Cap_ClientDynamicMask);
    EXPECT_TRUE(lastChange.EnabledCapFlags == 0ULL);
    EXPECT_TRUE(lastChange.MaxViewRange == ModernProtocol::DefaultViewRange);
}

void TestSilentInventorySyncNegotiationAndWireFrames()
{
    ModernProtocol::Dispatcher proto;
    std::vector<std::vector<uint8_t>> sentFrames;
    proto.SetSendCallback([&sentFrames](const uint8_t *data, size_t len) -> bool {
        sentFrames.emplace_back(data, data + len);
        return true;
    });

    // Constant bitmask and opcode parity with ModernUO (#456).
    EXPECT_TRUE(ModernProtocol::Cap_SilentInventorySync == (1ULL << 9));
    EXPECT_TRUE(ModernProtocol::Cap_SilentInventorySync == 0x0000000000000200ULL);
    EXPECT_TRUE(ModernProtocol::Cap_ClientDefaultMask == 0x00000000000006FFULL);
    EXPECT_TRUE(ModernProtocol::Cap_KnownMask == 0x00000000000007FFULL);
    EXPECT_TRUE(ModernProtocol::Cap_ClientDynamicMask == 0x00000000000007FFULL);
    EXPECT_TRUE(ModernProtocol::Op_InventorySync == 0x0Bu);
    EXPECT_TRUE(ModernProtocol::Cap_Atlas == (1ULL << 10));
    EXPECT_TRUE(ModernProtocol::Op_Atlas == 0x0Cu);
    EXPECT_TRUE(ModernProtocol::InventorySyncPayloadBytes == 4u);

    // Must NOT transmit before negotiation (100% vanilla-server safe).
    EXPECT_TRUE(!proto.SendInventorySyncRequest(0u));
    EXPECT_TRUE(sentFrames.empty());

    // The default mask advertises inventory sync and the atlas without dynamic view range.
    EXPECT_TRUE(proto.SendHello(ModernProtocol::Cap_ClientDefaultMask, 18u));
    const uint8_t expectedHello[16] = {
        0xF0u, 0x00u, 0x10u, 0xB0u, 0x01u, 0x00u, 0x01u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x06u, 0xFFu, 0x12u
    };
    EXPECT_TRUE(sentFrames.size() == 1u);
    EXPECT_TRUE(BytesEqual(sentFrames[0], expectedHello, sizeof(expectedHello)));

    // Still blocked before Welcome arrives.
    EXPECT_TRUE(!proto.SendInventorySyncRequest(0u));
    EXPECT_TRUE(sentFrames.size() == 1u);

    // Server Welcome grants Cap_SilentInventorySync (0x02FF).
    const uint8_t welcomeWithSync[16] = {
        0xF0u, 0x00u, 0x10u, 0xB0u, 0x02u, 0x00u, 0x01u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x02u, 0xFFu, 0x12u
    };
    EXPECT_TRUE(proto.HandlePacket(welcomeWithSync, sizeof(welcomeWithSync)));
    EXPECT_TRUE(proto.HasCap(ModernProtocol::Cap_SilentInventorySync));
    EXPECT_TRUE(!proto.HasCap(ModernProtocol::Cap_DynamicViewRange));

    // Exact 9-byte C -> S frame for full backpack sync (containerSerial == 0).
    EXPECT_TRUE(proto.SendInventorySyncRequest());
    EXPECT_TRUE(sentFrames.size() == 2u);
    const uint8_t expectedFullSync[9] = {
        0xF0u, 0x00u, 0x09u, 0xB0u, 0x0Bu, 0x00u, 0x00u, 0x00u, 0x00u
    };
    EXPECT_TRUE(BytesEqual(sentFrames[1], expectedFullSync, sizeof(expectedFullSync)));

    // Exact 9-byte C -> S frame for targeted sub-bag sync (containerSerial == 0x40001234).
    EXPECT_TRUE(proto.SendInventorySyncRequest(0x40001234u));
    EXPECT_TRUE(sentFrames.size() == 3u);
    const uint8_t expectedSubBagSync[9] = {
        0xF0u, 0x00u, 0x09u, 0xB0u, 0x0Bu, 0x40u, 0x00u, 0x12u, 0x34u
    };
    EXPECT_TRUE(BytesEqual(sentFrames[2], expectedSubBagSync, sizeof(expectedSubBagSync)));

    // Revoking Cap_SilentInventorySync mid-session immediately blocks further requests.
    const uint8_t revokeSync[16] = {
        0xF0u, 0x00u, 0x10u, 0xB0u, 0x02u, 0x00u, 0x01u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xFFu, 0x12u
    };
    EXPECT_TRUE(proto.HandlePacket(revokeSync, sizeof(revokeSync)));
    EXPECT_TRUE(!proto.HasCap(ModernProtocol::Cap_SilentInventorySync));
    EXPECT_TRUE(!proto.SendInventorySyncRequest(0u));
    EXPECT_TRUE(sentFrames.size() == 3u);
}

} // namespace

int main()
{
    TestBigEndianHelpers();
    TestGoldenHelloAndSingleHandshake();
    TestGoldenWelcomeAndRevokeOnlyWelcome();
    TestMultiSubscriberDispatchAndUnsubscribe();
    TestFramingBoundsUnknownOpsAndErrors();
    TestResetPreservesHandlersAcrossReconnect();
    TestDefaultDispatcherConvenienceApi();
    TestWelcomeIntersectsRequestedCaps();
    TestReentrantUnregisterAndResetDuringDispatch();
    TestDynamicViewRangeWelcomeClampRevocationAndReset();
    TestSilentInventorySyncNegotiationAndWireFrames();

    if (g_Failures != 0)
    {
        std::fprintf(stderr, "modern_protocol_test: %d failure(s)\n", g_Failures);
        return 1;
    }

    std::printf("modern_protocol_test: all tests passed\n");
    return 0;
}
