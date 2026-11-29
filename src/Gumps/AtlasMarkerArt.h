// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Atlas
{
enum class BankResource { Ore, Wood };

struct BankGrid
{
    int Width, Height;
};

constexpr BankGrid ResourceBankGrid(BankResource resource)
{
    return resource == BankResource::Ore ? BankGrid{ 8, 8 } : BankGrid{ 4, 3 };
}

constexpr int ResourceBankCenter(int coordinate, int size)
{
    return coordinate / size * size + size / 2;
}

uint16_t ResourceMarkerHue(BankResource resource, const std::wstring &label);

struct ProjectedResourceBank
{
    int X, Y; // The harvested tile, not the displayed bank center.
    float ScreenX, ScreenY;
    const std::wstring &Label;
};

struct ResourceCluster
{
    size_t Anchor;
    size_t Featured;
    std::vector<size_t> Banks;
};

std::vector<ResourceCluster> GroupResourceBanks(
    const std::vector<ProjectedResourceBank> &banks, BankResource resource, float iconSize, bool ilshenar);
std::wstring DescribeResourceCluster(
    const ResourceCluster &cluster, const std::vector<ProjectedResourceBank> &banks,
    BankResource resource, bool ilshenar);

bool FitMarkerArt(
    uint16_t graphic, const std::vector<uint16_t> &art, int width, int height, int size,
    std::vector<uint16_t> &pixels);
}
