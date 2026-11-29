// SPDX-License-Identifier: AGPL-3.0-or-later
#include "AtlasMarkerArt.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <utility>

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

// In mining progression order. Mixed clusters show the highest known tier.
constexpr std::pair<const wchar_t *, uint16_t> OreColors[] = {
    { L"Dull Copper", 0x973 }, { L"Shadow Iron", 0x966 }, { L"Copper", 0x96D },
    { L"Bronze", 0x972 }, { L"Gold", 0x8A5 }, { L"Agapite", 0x979 },
    { L"Verite", 0x89F }, { L"Valorite", 0x8AB }, { L"Blaze", 0x489 },
    { L"Ice", 0x480 }, { L"Toxic", 0x5F1 }, { L"Electrum", 0x4A4 },
    { L"Platinum", 0x482 },
};

struct WoodColor
{
    const wchar_t *Name;
    uint16_t Hue;
    int Tier, IlshenarTier;
};

constexpr WoodColor WoodColors[] = {
    { L"Pine", 0x715, 1, 1 }, { L"Ash", 0x4A7, 4, 2 }, { L"Mahogany", 0x650, 2, 3 },
    { L"Yew", 0x4A8, 8, 4 }, { L"Oak", 0x7DA, 3, 5 }, { L"Zircote", 0x53C, 5, 6 },
    { L"Ebony", 0x455, 6, 7 }, { L"Bamboo", 0x598, 7, 8 }, { L"Purple Heart", 0x56B, 12, 9 },
    { L"Redwood", 0x66A, 13, 10 }, { L"Petrified", 0x835, 14, 11 },
    { L"Heartwood", 0x4A9, 9, 9 }, { L"Bloodwood", 0x4AA, 10, 10 }, { L"Frostwood", 0x47F, 11, 11 },
};

struct ResourceStyle
{
    uint16_t Hue;
    int Tier;
};

ResourceStyle GetResourceStyle(BankResource resource, const std::wstring &label, bool ilshenar)
{
    constexpr wchar_t prefix[] = L"Excelsior ";
    constexpr size_t prefixLength = sizeof(prefix) / sizeof(wchar_t) - 1;
    const size_t start = label.compare(0, prefixLength, prefix) == 0 ? prefixLength : 0;
    const auto end = label.find(resource == BankResource::Ore ? L" ore" : L" logs", start);
    if (end == std::wstring::npos)
    {
        return {};
    }

    if (resource == BankResource::Wood)
    {
        for (const auto &entry : WoodColors)
        {
            if (label.compare(start, end - start, entry.Name) == 0)
            {
                return { entry.Hue, ilshenar ? entry.IlshenarTier : entry.Tier };
            }
        }
    }
    else
    {
        int tier = 0;
        for (const auto &entry : OreColors)
        {
            ++tier;
            if (label.compare(start, end - start, entry.first) == 0)
            {
                return { entry.second, tier };
            }
        }
    }
    return {};
}

int DiscoveryQuality(const std::wstring &label)
{
    if (label.find(L" (harvested)") != std::wstring::npos)
    {
        return 0;
    }
    return label.find(L" (unidentified ") != std::wstring::npos ? 1 : 2;
}
}

uint16_t ResourceMarkerHue(BankResource resource, const std::wstring &label)
{
    return GetResourceStyle(resource, label, false).Hue;
}

std::vector<ResourceCluster> GroupResourceBanks(
    const std::vector<ProjectedResourceBank> &banks, BankResource resource, float iconSize, bool ilshenar)
{
    const auto grid = ResourceBankGrid(resource);
    const auto tierOf = [&](const std::wstring &label) { return GetResourceStyle(resource, label, ilshenar).Tier; };
    using Cell = std::pair<int, int>;
    std::map<Cell, size_t> uniqueBanks;
    for (size_t i = 0; i < banks.size(); ++i)
    {
        const auto &bank = banks[i];
        const auto entry = uniqueBanks.emplace(Cell{ bank.X / grid.Width, bank.Y / grid.Height }, i);
        if (!entry.second)
        {
            const auto &previous = banks[entry.first->second].Label;
            if (std::make_pair(DiscoveryQuality(bank.Label), tierOf(bank.Label)) >
                std::make_pair(DiscoveryQuality(previous), tierOf(previous)))
            {
                entry.first->second = i;
            }
        }
    }

    std::vector<ResourceCluster> clusters;
    clusters.reserve(uniqueBanks.size());
    std::map<Cell, size_t> anchors;
    for (const auto &entry : uniqueBanks)
    {
        const size_t index = entry.second;
        const auto &bank = banks[index];
        const Cell cell{ int(std::floor(bank.ScreenX / iconSize)), int(std::floor(bank.ScreenY / iconSize)) };
        size_t nearest = clusters.size();
        float nearestDistance = 2 * iconSize * iconSize;
        for (int dx = -1; dx <= 1; ++dx)
        {
            for (int dy = -1; dy <= 1; ++dy)
            {
                const auto found = anchors.find({ cell.first + dx, cell.second + dy });
                if (found == anchors.end())
                {
                    continue;
                }
                const auto &anchor = banks[clusters[found->second].Anchor];
                const float x = std::abs(bank.ScreenX - anchor.ScreenX);
                const float y = std::abs(bank.ScreenY - anchor.ScreenY);
                const float distance = x * x + y * y;
                if (x < iconSize && y < iconSize &&
                    (distance < nearestDistance || (distance == nearestDistance && found->second < nearest)))
                {
                    nearest = found->second;
                    nearestDistance = distance;
                }
            }
        }

        if (nearest == clusters.size())
        {
            anchors.emplace(cell, nearest);
            clusters.push_back({ index, index, { index } });
            continue;
        }

        auto &cluster = clusters[nearest];
        cluster.Banks.push_back(index);
        if (tierOf(bank.Label) > tierOf(banks[cluster.Featured].Label))
        {
            cluster.Featured = index;
        }
    }
    return clusters;
}

std::wstring DescribeResourceCluster(
    const ResourceCluster &cluster, const std::vector<ProjectedResourceBank> &banks,
    BankResource resource, bool ilshenar)
{
    std::map<std::wstring, size_t> counts;
    for (const size_t index : cluster.Banks)
    {
        ++counts[banks[index].Label];
    }

    std::vector<std::pair<std::wstring, size_t>> byTier(counts.begin(), counts.end());
    std::stable_sort(byTier.begin(), byTier.end(), [&](const auto &a, const auto &b) {
        return GetResourceStyle(resource, a.first, ilshenar).Tier > GetResourceStyle(resource, b.first, ilshenar).Tier;
    });
    std::wstring text = std::to_wstring(cluster.Banks.size()) +
        (resource == BankResource::Ore ? L" ore banks" : L" wood banks");
    for (const auto &entry : byTier)
    {
        text += L"\n" + std::to_wstring(entry.second) + L" x ";
        text += entry.first;
    }
    return text;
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
