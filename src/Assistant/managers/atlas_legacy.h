// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace xuoassist
{
namespace Uoam
{

struct Player
{
    std::string Name;
    int Facet = -1;
    int X = 0;
    int Y = 0;
    bool Distress = false;
};

struct LinkOptions
{
    std::string Host;
    uint16_t Port = 2000;
    std::string Name;
    std::string Password;
    int PublishSeconds = 2;
    int QuerySeconds = 2;
};

struct LinkView
{
    bool Running = false;
    bool Connected = false;
    bool ChatAvailable = false;
    std::string Status;
    std::string Name;
    std::vector<Player> Players;
    std::vector<std::string> Chat;
};

bool Connect(LinkOptions options);
void RequestDisconnect();
void Disconnect();
void UpdatePosition(int facet, int x, int y);
void SetDistress(bool active);
bool SendChat(const std::string &text);
LinkView Snapshot();

} // namespace Uoam
} // namespace xuoassist
