// SPDX-License-Identifier: AGPL-3.0-or-later
#include "AtlasMarkerArt.h"

#include <algorithm>
#include <cmath>

namespace Atlas
{
namespace
{
int ShopSignShear(uint16_t graphic)
{
    // The two orientations of a wall sign are paired in tiledata. Its face follows
    // the one-pixel rise or fall of the tile's diagonal along the wall.
    if ((graphic >= 0x0BA3 && graphic <= 0x0C0E) ||
        graphic == 0x0B95 || graphic == 0x0B96)
    {
        return (graphic & 1) != 0 ? 1 : -1;
    }
    return 0;
}
}

bool FitMarkerArt(
    uint16_t graphic, const std::vector<uint16_t> &art, int width, int height, int size,
    std::vector<uint16_t> &pixels)
{
    if (width <= 0 || height <= 0 || size < 4 ||
        art.size() != static_cast<size_t>(width) * height)
    {
        return false;
    }

    const int shear = ShopSignShear(graphic);
    int left = width;
    int right = -1;
    int top = width + height;
    int bottom = -width;
    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            if (art[y * width + x] != 0)
            {
                const int row = y - shear * x;
                left = std::min(left, x);
                right = std::max(right, x);
                top = std::min(top, row);
                bottom = std::max(bottom, row);
            }
        }
    }
    if (right < left)
    {
        return false;
    }

    const int artWidth = right - left + 1;
    const int artHeight = bottom - top + 1;
    const float faceHeight = artHeight * (shear != 0 ? 0.75f : 1.0f);
    const int contentSize = size - 2;
    const float scale = std::min(float(contentSize) / artWidth, float(contentSize) / faceHeight);
    const int drawWidth = std::max(1, std::min(contentSize, int(std::lround(artWidth * scale))));
    const int drawHeight = std::max(1, std::min(contentSize, int(std::lround(faceHeight * scale))));
    const int xOffset = (size - drawWidth) / 2;
    const int yOffset = (size - drawHeight) / 2;
    pixels.assign(static_cast<size_t>(size) * size, 0);
    for (int y = 0; y < drawHeight; ++y)
    {
        const int faceY = top + (2 * y + 1) * artHeight / (2 * drawHeight);
        for (int x = 0; x < drawWidth; ++x)
        {
            const int sourceX = left + (2 * x + 1) * artWidth / (2 * drawWidth);
            const int sourceY = faceY + shear * sourceX;
            if (sourceY >= 0 && sourceY < height)
            {
                pixels[(y + yOffset) * size + x + xOffset] = art[sourceY * width + sourceX];
            }
        }
    }

    // Outline only source pixels. This keeps light signs readable on pale roofs
    // without drawing a badge behind them or letting the edge spread.
    constexpr uint16_t outline = 0x8421;
    for (int y = yOffset; y < yOffset + drawHeight; ++y)
    {
        for (int x = xOffset; x < xOffset + drawWidth; ++x)
        {
            const int index = y * size + x;
            if (pixels[index] == 0 || pixels[index] == outline)
            {
                continue;
            }
            for (const int neighbor : { index - 1, index + 1, index - size, index + size })
            {
                if (pixels[neighbor] == 0)
                {
                    pixels[neighbor] = outline;
                }
            }
        }
    }
    return true;
}
}
