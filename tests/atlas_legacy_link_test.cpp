// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Run two copies with distinct names against an isolated UOAM server.
#include "Assistant/managers/atlas_legacy.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

int main(int argc, char **argv)
{
    if (argc != 5)
    {
        std::cerr << "Expected host, port, name and peer name\n";
        return 2;
    }

    namespace Link = xuoassist::Uoam;
    const std::string mine = argv[3];
    const std::string peer = argv[4];
    const int initialX = mine < peer ? 1400 : 1550;
    const int expectedX = mine < peer ? 1550 : 1400;
    const char *password = std::getenv("ATLAS_LINK_TEST_PASSWORD");
    Link::UpdatePosition(1, initialX, 1690);
    Link::SetDistress(true);
    if (!Link::Connect({ argv[1], uint16_t(std::atoi(argv[2])), mine,
        password != nullptr ? password : "atlas-test", 1, 1 }))
    {
        return 1;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(14);
    bool sent = false;
    bool trackedPeer = false;
    bool trackedMovement = false;
    while (std::chrono::steady_clock::now() < deadline)
    {
        const auto state = Link::Snapshot();
        if (!state.Running)
        {
            std::cerr << state.Status << '\n';
            break;
        }
        for (const auto &player : state.Players)
        {
            if (player.Name == peer && player.Facet == 1 && player.Y == 1690 && player.Distress)
            {
                trackedPeer |= player.X == expectedX || player.X == expectedX + 1;
                trackedMovement |= player.X == expectedX + 1;
            }
        }
        if (trackedPeer && !sent)
        {
            sent = Link::SendChat("hello from " + mine);
            Link::UpdatePosition(1, initialX + 1, 1690);
        }
        const auto expected = peer + ": hello from " + peer;
        if (sent && trackedMovement && std::find(state.Chat.begin(), state.Chat.end(), expected) != state.Chat.end())
        {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            Link::Disconnect();
            std::cout << mine << ": tracking, distress, and chat passed\n";
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(75));
    }

    const auto failed = Link::Snapshot();
    std::cerr << mine << ": " << failed.Status << ", " << failed.Players.size()
              << " player(s), " << failed.Chat.size() << " messages\n";
    Link::Disconnect();
    return 1;
}
