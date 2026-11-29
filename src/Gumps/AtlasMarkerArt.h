// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace Atlas
{
uint16_t OreMarkerHue(const std::wstring &label);

bool FitMarkerArt(
    uint16_t graphic, const std::vector<uint16_t> &art, int width, int height, int size,
    std::vector<uint16_t> &pixels);
}
