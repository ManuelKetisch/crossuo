// SPDX-License-Identifier: AGPL-3.0-or-later
#include "AtlasIconFile.h"

#include <external/gfx/stb_image.h>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>

namespace Atlas
{
namespace
{
constexpr int MaxDimension = 256;

uint16_t Read16(const uint8_t *p)
{
    return uint16_t(p[0] | (uint16_t(p[1]) << 8));
}

uint32_t Read32(const uint8_t *p)
{
    return Read16(p) | (uint32_t(Read16(p + 2)) << 16);
}

bool DecodePng(const uint8_t *data, size_t size, IconImage &image)
{
    int components;
    if (!stbi_info_from_memory(data, int(size), &image.Width, &image.Height, &components) ||
        image.Width < 1 || image.Height < 1 || image.Width > MaxDimension ||
        image.Height > MaxDimension)
    {
        return false;
    }
    auto *pixels = stbi_load_from_memory(
        data, int(size), &image.Width, &image.Height, &components, 4);
    if (pixels == nullptr)
    {
        return false;
    }
    image.Pixels.assign(pixels, pixels + size_t(image.Width) * image.Height * 4);
    stbi_image_free(pixels);
    return true;
}

uint8_t Bitfield(uint32_t value, uint32_t mask, uint8_t fallback)
{
    if (mask == 0)
    {
        return fallback;
    }
    while ((mask & 1u) == 0)
    {
        mask >>= 1u;
        value >>= 1u;
    }
    return uint8_t(((uint64_t(value & mask) * 255) + (mask / 2)) / mask);
}

bool DecodeDib(const uint8_t *data, size_t size, IconImage &image)
{
    if (size < 40)
    {
        return false;
    }
    const auto headerSize = Read32(data);
    const auto width = Read32(data + 4);
    const auto heightWithMask = static_cast<int32_t>(Read32(data + 8));
    const int bits = Read16(data + 14);
    const auto compression = Read32(data + 16);
    const auto colorCount = Read32(data + 32);
    if (headerSize < 40 || headerSize > size || width < 1 || width > MaxDimension ||
        heightWithMask == 0 || heightWithMask < -2 * MaxDimension ||
        heightWithMask > 2 * MaxDimension || (heightWithMask % 2) != 0 ||
        Read16(data + 12) != 1 || (bits != 1 && bits != 4 && bits != 8 &&
        bits != 16 && bits != 24 && bits != 32) ||
        (compression != 0 && ((compression != 3 && compression != 6) || (bits != 16 && bits != 32))))
    {
        return false;
    }
    const auto height = size_t(std::abs(heightWithMask) / 2);
    size_t colorOffset = headerSize;
    std::array<uint32_t, 4> masks = { 0x7c00, 0x03e0, 0x001f, 0 };
    if (compression != 0)
    {
        const size_t masksSize = compression == 6 ? 16 : 12;
        if (size < 40 + masksSize || (headerSize != 40 && headerSize < 40 + masksSize))
        {
            return false;
        }
        for (size_t i = 0; i < masks.size(); ++i)
        {
            masks[i] = 40 + i * 4 + 4 <= std::max(size_t(headerSize), 40 + masksSize)
                ? Read32(data + 40 + i * 4) : 0;
        }
        if (headerSize == 40)
        {
            colorOffset += masksSize;
        }
    }

    const size_t palette = bits <= 8 ? (colorCount != 0 ? colorCount : 1u << bits) : colorCount;
    if (palette > 256 || palette > (size - colorOffset) / 4)
    {
        return false;
    }
    const size_t xorOffset = colorOffset + palette * 4;
    const size_t xorStride = ((size_t(width) * bits + 31) / 32) * 4;
    const size_t andStride = ((size_t(width) + 31) / 32) * 4;
    if (xorStride * height > size - xorOffset)
    {
        return false;
    }
    const size_t andOffset = xorOffset + xorStride * height;
    const bool hasMask = andStride * height <= size - andOffset;
    if (!hasMask && bits < 32)
    {
        return false;
    }

    image.Width = int(width);
    image.Height = int(height);
    image.Pixels.resize(width * height * 4);
    bool hasAlpha = false;
    for (size_t y = 0; y < height; ++y)
    {
        const size_t row = heightWithMask > 0 ? height - y - 1 : y;
        const auto *colors = data + xorOffset + row * xorStride;
        for (size_t x = 0; x < width; ++x)
        {
            auto *pixel = image.Pixels.data() + (y * width + x) * 4;
            if (bits <= 8)
            {
                const auto index = (colors[x * bits / 8] >> (8 - bits - x * bits % 8)) & ((1 << bits) - 1);
                if (size_t(index) >= palette)
                {
                    return false;
                }
                const auto *entry = data + colorOffset + index * 4;
                pixel[0] = entry[2];
                pixel[1] = entry[1];
                pixel[2] = entry[0];
                pixel[3] = 255;
            }
            else if (compression != 0 || bits == 16)
            {
                const auto value = bits == 16 ? Read16(colors + x * 2) : Read32(colors + x * 4);
                for (int i = 0; i < 4; ++i)
                {
                    pixel[i] = Bitfield(value, masks[i], 255);
                }
                hasAlpha |= masks[3] != 0 && pixel[3] != 0;
            }
            else
            {
                const auto *entry = colors + x * (bits / 8);
                pixel[0] = entry[2];
                pixel[1] = entry[1];
                pixel[2] = entry[0];
                pixel[3] = bits == 32 ? entry[3] : 255;
                hasAlpha |= bits == 32 && pixel[3] != 0;
            }
        }
    }

    for (size_t y = 0; y < height; ++y)
    {
        const size_t row = heightWithMask > 0 ? height - y - 1 : y;
        for (size_t x = 0; x < width; ++x)
        {
            auto &alpha = image.Pixels[(y * width + x) * 4 + 3];
            if (hasMask && (data[andOffset + row * andStride + x / 8] & (0x80 >> (x % 8))))
            {
                alpha = 0;
            }
            else if (!hasAlpha)
            {
                alpha = 255;
            }
        }
    }
    return true;
}

} // namespace

bool DecodeIcon(const uint8_t *data, size_t size, IconImage &image)
{
    constexpr size_t HeaderSize = 6;
    constexpr size_t EntrySize = 16;
    if (data == nullptr || size < HeaderSize || size > 4 * 1024 * 1024 || Read16(data) != 0)
    {
        return false;
    }
    const auto type = Read16(data + 2);
    const auto count = Read16(data + 4);
    if ((type != 1 && type != 2) || count == 0 || count > 256 || count > (size - HeaderSize) / EntrySize)
    {
        return false;
    }

    const size_t frameStart = HeaderSize + count * EntrySize;
    int bestScore = 0;
    for (size_t i = 0; i < count; ++i)
    {
        const auto *entry = data + HeaderSize + i * EntrySize;
        const auto bytes = Read32(entry + 8);
        const auto offset = Read32(entry + 12);
        if (offset < frameStart || offset > size || bytes < 8 || bytes > size - offset)
        {
            continue;
        }

        const auto *frame = data + offset;
        const int width = entry[0] != 0 ? entry[0] : 256;
        const int height = entry[1] != 0 ? entry[1] : 256;
        const int score = std::min(width, height);
        if (score < bestScore)
        {
            continue;
        }
        IconImage candidate;
        const uint8_t pngSignature[] = { 137, 80, 78, 71, 13, 10, 26, 10 };
        const bool png = std::memcmp(frame, pngSignature, sizeof(pngSignature)) == 0;
        if (!(png ? DecodePng(frame, bytes, candidate) : DecodeDib(frame, bytes, candidate)) ||
            candidate.Width != width || candidate.Height != height)
        {
            continue;
        }

        candidate.HotX = type == 2 ? Read16(entry + 4) : candidate.Width / 2;
        candidate.HotY = type == 2 ? Read16(entry + 6) : candidate.Height / 2;
        if (candidate.HotX >= candidate.Width || candidate.HotY >= candidate.Height)
        {
            continue;
        }
        bestScore = score;
        image = std::move(candidate);
    }
    return bestScore > 0;
}
} // namespace Atlas
