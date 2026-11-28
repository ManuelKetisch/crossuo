// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Atlas
{
struct IconImage
{
    int Width = 0;
    int Height = 0;
    int HotX = 0;
    int HotY = 0;
    std::vector<uint8_t> Pixels;
};

bool DecodeIcon(const uint8_t *data, size_t size, IconImage &image);
}
