// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Atlas
{
uint16_t OreMarkerHue(const std::wstring &label);

constexpr int OreBankSize = 8;
constexpr int OreBankCenter(int coordinate)
{
    return coordinate / OreBankSize * OreBankSize + OreBankSize / 2;
}

struct ProjectedOreBank
{
    int X, Y; // The harvested tile, not the displayed bank center.
    float ScreenX, ScreenY;
    const std::wstring &Label;
};

struct OreCluster
{
    size_t Anchor;
    size_t Featured;
    std::vector<size_t> Banks;
};

std::vector<OreCluster> GroupOreBanks(const std::vector<ProjectedOreBank> &banks, float iconSize);
std::wstring DescribeOreCluster(const OreCluster &cluster, const std::vector<ProjectedOreBank> &banks);

bool FitMarkerArt(
    uint16_t graphic, const std::vector<uint16_t> &art, int width, int height, int size,
    std::vector<uint16_t> &pixels);
}
