// SPDX-License-Identifier: AGPL-3.0-or-later

#include "atlas_legacy.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#if !defined(XUO_EMSC)
#include <curl/curl.h>
#endif

namespace xuoassist
{
namespace Uoam
{
namespace
{
std::mutex linkMutex;
LinkView linkView;
Player localPosition;
std::deque<std::string> outgoingChat;

#if !defined(XUO_EMSC)
using Bytes = std::vector<uint8_t>;
using Clock = std::chrono::steady_clock;
std::atomic<bool> stopping{ false };
struct LinkThread
{
    std::thread Thread;

    ~LinkThread()
    {
        stopping = true;
        if (Thread.joinable())
        {
            Thread.join();
        }
    }
};

LinkThread worker;

constexpr size_t HeaderSize = 16;
constexpr size_t RpcHeaderSize = 24;
constexpr size_t PasswordSize = 20;
constexpr size_t PlayerSize = 92;
constexpr size_t NameSize = 64;
constexpr size_t MaxWireSize = 16384;
constexpr size_t MessageLimit = 200;
constexpr char Facets[] = { 'f', 't', 'i', 'm' };

// Interface and transfer syntax identifiers from UOAM 8.2's RPC descriptors.
constexpr uint8_t TrackingInterface[] = {
    0x10, 0x66, 0x15, 0x9e, 0x5c, 0x7b, 0xd2, 0x11,
    0xb8, 0xcf, 0x00, 0x80, 0xc7, 0x97, 0x1b, 0xe1
};
constexpr uint8_t ChatInterface[] = {
    0xa2, 0xa0, 0x6e, 0xd7, 0xf0, 0x2c, 0xb9, 0x46,
    0xa8, 0x7b, 0xe4, 0x22, 0x77, 0xbc, 0x1e, 0xf2
};
constexpr uint8_t NdrSyntax[] = {
    0x04, 0x5d, 0x88, 0x8a, 0xeb, 0x1c, 0xc9, 0x11,
    0x9f, 0xe8, 0x08, 0x00, 0x2b, 0x10, 0x48, 0x60
};

uint32_t Read32(const uint8_t *data)
{
    return uint32_t(data[0]) | uint32_t(data[1]) << 8 |
           uint32_t(data[2]) << 16 | uint32_t(data[3]) << 24;
}

void Write32(Bytes &bytes, size_t offset, uint32_t value)
{
    for (size_t i = 0; i < 4; ++i)
    {
        bytes[offset + i] = static_cast<uint8_t>(value >> (8 * i));
    }
}

void Append32(Bytes &bytes, uint32_t value)
{
    const size_t offset = bytes.size();
    bytes.resize(offset + 4);
    Write32(bytes, offset, value);
}

void Align(Bytes &bytes)
{
    bytes.resize((bytes.size() + 3) & ~size_t(3));
}

Bytes Envelope(uint8_t type, uint32_t sequence, size_t length)
{
    Bytes packet(length);
    packet[0] = 5;
    packet[2] = type;
    packet[3] = 3;
    packet[4] = 0x10;
    Write32(packet, 8, static_cast<uint32_t>(length));
    Write32(packet, 12, sequence);
    return packet;
}

Bytes BindPacket(uint32_t group, bool chat, uint8_t context, uint32_t sequence)
{
    auto packet = Envelope(11, sequence, 72);
    packet[16] = packet[18] = 0xd0;
    packet[17] = packet[19] = 0x16;
    Write32(packet, 20, group);
    packet[24] = 1;
    packet[28] = context;
    packet[30] = 1;
    std::copy_n(chat ? ChatInterface : TrackingInterface, 16, packet.begin() + 32);
    packet[48] = 1;
    std::copy_n(NdrSyntax, 16, packet.begin() + 52);
    packet[68] = 2;
    return packet;
}

Bytes Request(const LinkOptions &options, uint8_t operation, uint8_t context, size_t extra,
    uint32_t sequence)
{
    auto packet = Envelope(0, sequence, RpcHeaderSize + 24 + extra);
    Write32(packet, 16, static_cast<uint32_t>(packet.size() - RpcHeaderSize));
    packet[20] = context;
    packet[22] = operation;
    std::copy(options.Password.begin(), options.Password.end(), packet.begin() + RpcHeaderSize);
    return packet;
}

Bytes LocationPacket(
    const LinkOptions &options, const Player &position, uint8_t operation, uint32_t sequence)
{
    auto packet = Request(options, operation, 0, PlayerSize, sequence);
    auto *record = packet.data() + 48;
    std::copy(options.Name.begin(), options.Name.end(), record);
    record[78] = position.Distress ? 1 : 0;
    if (position.Facet >= 0 && size_t(position.Facet) < sizeof(Facets))
    {
        record[79] = Facets[position.Facet];
        Write32(packet, 48 + 80, static_cast<uint32_t>(position.X));
        Write32(packet, 48 + 84, static_cast<uint32_t>(position.Y));
    }
    return packet;
}

void AppendString(Bytes &packet, const std::string &text)
{
    const auto count = static_cast<uint32_t>(text.size() + 1);
    Append32(packet, 0x00020000);
    Append32(packet, count);
    Append32(packet, 0);
    Append32(packet, count);
    packet.insert(packet.end(), text.begin(), text.end());
    packet.push_back(0);
}

void FinishRequest(Bytes &packet)
{
    Write32(packet, 8, static_cast<uint32_t>(packet.size()));
    Write32(packet, 16, static_cast<uint32_t>(packet.size() - RpcHeaderSize));
}

Bytes ChatPollPacket(const LinkOptions &options, uint8_t context, uint32_t sequence)
{
    auto packet = Request(options, 1, context, 0, sequence);
    AppendString(packet, options.Name);
    FinishRequest(packet);
    return packet;
}

Bytes MessagePacket(
    const LinkOptions &options, const std::string &text, uint8_t context, uint32_t sequence)
{
    auto packet = Request(options, 0, context, 0, sequence);
    Append32(packet, 0); // no recipient means a message to the session
    Append32(packet, 1);
    AppendString(packet, options.Name);
    Align(packet);
    Append32(packet, static_cast<uint32_t>(text.size() + 1));
    Append32(packet, 0x00020004);
    Append32(packet, static_cast<uint32_t>(text.size() + 1));
    packet.insert(packet.end(), text.begin(), text.end());
    packet.push_back(0);
    FinishRequest(packet);
    return packet;
}

std::string ReadText(const uint8_t *source, size_t length)
{
    std::string text;
    for (size_t i = 0; i < length && source[i] != 0; ++i)
    {
        const auto c = source[i];
        text.push_back(c >= 32 && c <= 126 ? static_cast<char>(c) : '?');
    }
    return text;
}

bool ReadPlayers(const Bytes &packet, std::vector<Player> &players)
{
    if (packet.size() < 40)
    {
        return false;
    }
    const auto count = Read32(packet.data() + 24);
    if (count > 128 || Read32(packet.data() + 32) != count ||
        packet.size() != 40 + size_t(count) * PlayerSize)
    {
        return false;
    }
    for (uint32_t i = 0; i < count; ++i)
    {
        const auto *record = packet.data() + 36 + i * PlayerSize;
        auto name = ReadText(record, NameSize);
        const auto facet = std::find(std::begin(Facets), std::end(Facets), static_cast<char>(record[79]));
        const auto x = Read32(record + 80);
        const auto y = Read32(record + 84);
        if (name.empty() || facet == std::end(Facets) || x >= 8192 || y >= 8192)
        {
            continue;
        }
        players.push_back({ std::move(name), int(facet - std::begin(Facets)),
            int(x), int(y), record[78] != 0 });
    }
    return true;
}

std::string ReadMessage(const Bytes &packet)
{
    if (packet.size() < 56 || Read32(packet.data() + 24) != 1 ||
        Read32(packet.data() + 28) == 0)
    {
        return {};
    }
    const auto nameCount = Read32(packet.data() + 40);
    if (nameCount == 0 || nameCount > NameSize || packet.size() < 44 + nameCount ||
        Read32(packet.data() + 36) != 0)
    {
        return {};
    }
    const size_t position = (44 + nameCount + 3) & ~size_t(3);
    if (packet.size() < position + 12)
    {
        return {};
    }
    const auto count = Read32(packet.data() + position);
    if (count < 2 || count > 1024 || Read32(packet.data() + position + 4) == 0 ||
        Read32(packet.data() + position + 8) != count ||
        count > packet.size() - position - 12)
    {
        return {};
    }
    const auto name = ReadText(packet.data() + 44, nameCount);
    const auto message = ReadText(packet.data() + position + 12, count);
    return name.empty() || message.empty() ? std::string() : name + ": " + message;
}

class Connection
{
public:
    ~Connection()
    {
        if (m_Handle)
        {
            curl_easy_cleanup(m_Handle);
        }
    }

    bool Open(const LinkOptions &options)
    {
        if (m_Handle)
        {
            curl_easy_cleanup(m_Handle);
        }
        m_Sequence = 1;
        m_ReplyIds = ReplyIds::Unknown;
        m_Handle = curl_easy_init();
        if (!m_Handle)
        {
            return false;
        }
        const auto host = options.Host.find(':') != std::string::npos && options.Host.front() != '['
            ? "[" + options.Host + "]" : options.Host;
        const auto url = "http://" + host + ":" + std::to_string(options.Port);
        curl_easy_setopt(m_Handle, CURLOPT_URL, url.c_str());
        curl_easy_setopt(m_Handle, CURLOPT_PROXY, "");
        curl_easy_setopt(m_Handle, CURLOPT_CONNECT_ONLY, 1L);
        curl_easy_setopt(m_Handle, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
        curl_easy_setopt(m_Handle, CURLOPT_TIMEOUT_MS, 5000L);
        curl_easy_setopt(m_Handle, CURLOPT_NOSIGNAL, 1L);
        return !stopping && curl_easy_perform(m_Handle) == CURLE_OK;
    }

    bool Bind(bool chat, uint32_t &group, uint8_t context = 0)
    {
        m_Context = context;
        Bytes response;
        if (!Exchange(BindPacket(group, chat, context, m_Sequence), response, 12) ||
            response.size() < RpcHeaderSize)
        {
            return false;
        }
        group = Read32(response.data() + 20);
        return true;
    }

    bool Publish(const LinkOptions &options, const Player &position, bool first = false)
    {
        Bytes response;
        return Exchange(LocationPacket(options, position, first ? 0 : 1, m_Sequence), response, 2) &&
               response.size() == 28 && Read32(response.data() + RpcHeaderSize) == 0;
    }

    bool Poll(const LinkOptions &options, std::vector<Player> &players)
    {
        Bytes response;
        return Exchange(Request(options, 2, 0, 0, m_Sequence), response, 2) &&
               ReadPlayers(response, players);
    }

    bool OpenChat(const LinkOptions &options, uint32_t group, std::string &message)
    {
        // The original client binds context zero. uoamhub dispatches chat on context one.
        for (const uint8_t context : { 0, 1 })
        {
            uint32_t association = group;
            if (Open(options) && Bind(true, association, context) && ExchangeChat(options, {}, message))
            {
                return true;
            }
        }
        return false;
    }

    bool ExchangeChat(const LinkOptions &options, const std::string &out, std::string &message)
    {
        Bytes response;
        if (!out.empty())
        {
            if (!Exchange(MessagePacket(options, out, m_Context, m_Sequence), response, 2) ||
                response.size() != 28 || Read32(response.data() + RpcHeaderSize) != 0)
            {
                return false;
            }
            response.clear();
        }
        if (!Exchange(ChatPollPacket(options, m_Context, m_Sequence), response, 2) || response.size() < 44)
        {
            return false;
        }
        message = ReadMessage(response);
        return true;
    }

private:
    enum class ReplyIds { Unknown, Echo, FixedOne };
    CURL *m_Handle = nullptr;
    uint32_t m_Sequence = 1;
    uint8_t m_Context = 0;
    ReplyIds m_ReplyIds = ReplyIds::Unknown;

    bool ValidReplyId(uint32_t request, uint32_t reply)
    {
        if (m_ReplyIds == ReplyIds::FixedOne)
        {
            return reply == 1;
        }
        if (request == reply)
        {
            if (request != 1)
            {
                m_ReplyIds = ReplyIds::Echo;
            }
            return true;
        }
        // The original standalone server under Wine responds with call ID 1.
        // Each socket has only one outstanding request.
        if (m_ReplyIds == ReplyIds::Unknown && reply == 1)
        {
            m_ReplyIds = ReplyIds::FixedOne;
            return true;
        }
        return false;
    }

    bool Transfer(void *buffer, size_t length, bool send, Clock::time_point deadline)
    {
        size_t offset = 0;
        while (!stopping && offset < length && Clock::now() < deadline)
        {
            size_t transferred = 0;
            const auto code = send
                ? curl_easy_send(m_Handle, static_cast<char *>(buffer) + offset, length - offset, &transferred)
                : curl_easy_recv(m_Handle, static_cast<char *>(buffer) + offset, length - offset, &transferred);
            if (code == CURLE_AGAIN)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            else if (code != CURLE_OK || transferred == 0)
            {
                return false;
            }
            else
            {
                offset += transferred;
            }
        }
        return offset == length;
    }

    bool Exchange(Bytes request, Bytes &response, uint8_t expectedType)
    {
        const auto deadline = Clock::now() + std::chrono::seconds(3);
        const uint32_t sequence = m_Sequence++;
        if (!Transfer(request.data(), request.size(), true, deadline))
        {
            return false;
        }

        bool first = true;
        while (response.size() < MaxWireSize)
        {
            Bytes fragment(HeaderSize);
            if (!Transfer(fragment.data(), fragment.size(), false, deadline) ||
                fragment[0] != 5 || fragment[1] != 0 || fragment[2] != expectedType ||
                fragment[4] != 0x10 || !ValidReplyId(sequence, Read32(fragment.data() + 12)) ||
                ((fragment[3] & 1u) != 0) != first)
            {
                return false;
            }
            const size_t size = Read32(fragment.data() + 8);
            const size_t prefix = first ? 0 : RpcHeaderSize;
            if (size < RpcHeaderSize || size - prefix > MaxWireSize - response.size() ||
                (!first && expectedType != 2))
            {
                return false;
            }
            fragment.resize(size);
            if (!Transfer(fragment.data() + HeaderSize, size - HeaderSize, false, deadline))
            {
                return false;
            }
            response.insert(response.end(), fragment.begin() + prefix, fragment.end());
            if ((fragment[3] & 2u) != 0)
            {
                return true;
            }
            first = false;
        }
        return false;
    }
};

bool Ascii(const std::string &text)
{
    return std::all_of(text.begin(), text.end(), [](unsigned char c) { return c >= 32 && c <= 126; });
}

void Run(LinkOptions options)
{
    Connection tracking;
    Connection chat;
    uint32_t group = 0;
    bool healthy = tracking.Open(options) && tracking.Bind(false, group);
    Player position;
    {
        std::lock_guard<std::mutex> guard(linkMutex);
        position = localPosition;
    }
    healthy = healthy && tracking.Publish(options, position, true);
    std::string initialMessage;
    bool chatReady = healthy && chat.OpenChat(options, group, initialMessage);
    {
        std::lock_guard<std::mutex> guard(linkMutex);
        linkView.Connected = healthy;
        linkView.ChatAvailable = chatReady;
        if (!initialMessage.empty())
        {
            linkView.Chat.push_back(std::move(initialMessage));
        }
        linkView.Status = healthy ? (chatReady ? "Linked" : "Linked — chat unavailable") : "Could not join the UOAM session.";
    }

    auto publishAt = Clock::now() + std::chrono::seconds(options.PublishSeconds);
    auto queryAt = Clock::now();
    auto chatAt = Clock::now();
    while (healthy && !stopping)
    {
        const auto now = Clock::now();
        if (now >= publishAt)
        {
            {
                std::lock_guard<std::mutex> guard(linkMutex);
                position = localPosition;
            }
            healthy = tracking.Publish(options, position);
            publishAt = now + std::chrono::seconds(options.PublishSeconds);
        }
        if (healthy && now >= queryAt)
        {
            std::vector<Player> players;
            healthy = tracking.Poll(options, players);
            if (healthy)
            {
                std::lock_guard<std::mutex> guard(linkMutex);
                linkView.Players = std::move(players);
            }
            queryAt = now + std::chrono::seconds(options.QuerySeconds);
        }
        if (healthy && chatReady && now >= chatAt)
        {
            std::string outgoing;
            {
                std::lock_guard<std::mutex> guard(linkMutex);
                if (!outgoingChat.empty())
                {
                    outgoing = std::move(outgoingChat.front());
                    outgoingChat.pop_front();
                }
            }
            std::string received;
            chatReady = chat.ExchangeChat(options, outgoing, received);
            std::lock_guard<std::mutex> guard(linkMutex);
            if (!chatReady)
            {
                linkView.Status = "Linked — chat unavailable";
                linkView.ChatAvailable = false;
                outgoingChat.clear();
            }
            if (!received.empty())
            {
                if (linkView.Chat.size() == 64)
                {
                    linkView.Chat.erase(linkView.Chat.begin());
                }
                linkView.Chat.push_back(std::move(received));
            }
            chatAt = now + std::chrono::milliseconds(400);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }

    std::lock_guard<std::mutex> guard(linkMutex);
    if (linkView.Connected)
    {
        linkView.Status = stopping ? "Disconnected" : "UOAM connection closed.";
    }
    linkView.Connected = false;
    linkView.ChatAvailable = false;
    linkView.Running = false;
    linkView.Players.clear();
    outgoingChat.clear();
}
#endif
} // namespace

bool Connect(LinkOptions options)
{
#if defined(XUO_EMSC)
    (void)options;
    std::lock_guard<std::mutex> guard(linkMutex);
    linkView.Status = "Legacy UOAM links require the desktop client.";
    return false;
#else
    const bool hostValid = !options.Host.empty() && options.Host.size() <= 253 &&
        std::all_of(options.Host.begin(), options.Host.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '.' || c == '-' || c == ':' || c == '[' || c == ']';
        });
    if (!hostValid || options.Port == 0 || options.Name.empty() || options.Name.size() >= NameSize ||
        options.Password.size() >= PasswordSize || !Ascii(options.Name) || !Ascii(options.Password))
    {
        return false;
    }
    {
        std::lock_guard<std::mutex> guard(linkMutex);
        if (linkView.Running)
        {
            return false;
        }
    }
    if (worker.Thread.joinable())
    {
        worker.Thread.join();
    }

    options.PublishSeconds = std::max(1, std::min(20, options.PublishSeconds));
    options.QuerySeconds = std::max(1, std::min(20, options.QuerySeconds));
    stopping = false;
    {
        std::lock_guard<std::mutex> guard(linkMutex);
        linkView = {};
        linkView.Name = options.Name;
        linkView.Status = "Connecting";
        linkView.Running = true;
    }
    worker.Thread = std::thread(Run, std::move(options));
    return true;
#endif
}

void RequestDisconnect()
{
#if !defined(XUO_EMSC)
    stopping = true;
#endif
}

void Disconnect()
{
#if !defined(XUO_EMSC)
    stopping = true;
    if (worker.Thread.joinable())
    {
        worker.Thread.join();
    }
#endif
    std::lock_guard<std::mutex> guard(linkMutex);
    linkView = {};
    localPosition.Distress = false;
    outgoingChat.clear();
}

void UpdatePosition(int facet, int x, int y)
{
    std::lock_guard<std::mutex> guard(linkMutex);
    localPosition.Facet = facet;
    localPosition.X = x;
    localPosition.Y = y;
}

void SetDistress(bool active)
{
    std::lock_guard<std::mutex> guard(linkMutex);
    localPosition.Distress = active;
}

bool SendChat(const std::string &text)
{
#if !defined(XUO_EMSC)
    std::lock_guard<std::mutex> guard(linkMutex);
    if (linkView.ChatAvailable && !text.empty() && text.size() <= MessageLimit &&
        Ascii(text) && outgoingChat.size() < 8)
    {
        outgoingChat.push_back(text);
        return true;
    }
#else
    (void)text;
#endif
    return false;
}

LinkView Snapshot()
{
    std::lock_guard<std::mutex> guard(linkMutex);
    return linkView;
}

} // namespace Uoam
} // namespace xuoassist
