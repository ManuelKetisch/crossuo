// SPDX-License-Identifier: AGPL-3.0-or-later
#include "Gumps/AtlasMarkerArt.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>

namespace
{
void Check(bool condition)
{
    if (!condition)
    {
        std::cerr << "Atlas marker art fixture failed\n";
        std::exit(1);
    }
}

std::vector<uint16_t> Sign(int shear)
{
    const int width = 24;
    std::vector<uint16_t> art(width * 48);
    for (int y = 0; y < 8; ++y)
    {
        for (int x = 0; x < 12; ++x)
        {
            art[(20 + y + shear * x) * width + x + 6] = x < 6 ? 0xFFFF : 0xF123;
        }
    }
    return art;
}

void CheckOreClusters()
{
    using namespace Atlas;
    Check(OreBankCenter(800) == 804 && OreBankCenter(807) == 804 && OreBankCenter(808) == 812);

    const std::wstring iron = L"Iron ore", copper = L"Copper ore (harvested)", gold = L"Gold ore",
                      unknown = L"Iron ore (unidentified metal)", platinum = L"Platinum ore";
    std::vector<ProjectedOreBank> banks = {
        { 803, 900, 0, 0, iron },
        { 807, 903, 0, 0, copper }, // A duplicate bank from an older marker feed.
        { 808, 903, 0, 0, gold },
        { 800, 909, 0, 0, unknown },
        { 817, 905, 0, 0, platinum },
        { 832, 900, 0, 0, iron },
    };
    const auto project = [&](float scale, float shift, bool rotated) {
        for (auto &bank : banks)
        {
            const float x = float(OreBankCenter(bank.X) - 804) / scale;
            const float y = float(OreBankCenter(bank.Y) - 900) / scale;
            bank.ScreenX = shift + (rotated ? x - y : x);
            bank.ScreenY = shift + (rotated ? x + y : y);
        }
    };

    // This group crosses the grid used for neighbor lookup. Pan without changing its contents.
    for (const float shift : { -2.0f, 23.0f })
    {
        project(1.0f, shift, false);
        const auto groups = GroupOreBanks(banks, 24);
        Check(groups.size() == 2 && groups[0].Banks.size() == 4 && groups[1].Banks.size() == 1);
        Check(OreMarkerHue(banks[groups[0].Featured].Label) == 0x482);
        Check(DescribeOreCluster(groups[0], banks) ==
            L"4 ore banks\n1 x Platinum ore\n1 x Gold ore\n1 x Iron ore\n1 x Iron ore (unidentified metal)");
    }

    // Adjacent bank centers are 32 pixels apart at maximum zoom, even when harvested tiles touch.
    for (const bool rotated : { false, true })
    {
        project(0.25f, 0.0f, rotated);
        const auto groups = GroupOreBanks(banks, 24);
        Check(groups.size() == 5);
        Check(std::all_of(groups.begin(), groups.end(), [](const auto &group) { return group.Banks.size() == 1; }));
        Check(std::any_of(groups.begin(), groups.end(), [&](const auto &group) {
            const auto &marker = banks[group.Featured];
            return marker.X == 808 && marker.Y == 903 && OreMarkerHue(marker.Label) == 0x8A5;
        }));
    }
}
}

int main()
{
    Check(Atlas::OreMarkerHue(L"Iron ore") == 0);
    Check(Atlas::OreMarkerHue(L"Dull Copper ore") == 0x973);
    Check(Atlas::OreMarkerHue(L"Shadow Iron ore") == 0x966);
    Check(Atlas::OreMarkerHue(L"Copper ore") == 0x96D);
    Check(Atlas::OreMarkerHue(L"Gold ore (harvested)") == 0x8A5);
    Check(Atlas::OreMarkerHue(L"Valorite ore") == 0x8AB);
    Check(Atlas::OreMarkerHue(L"Excelsior Agapite ore") == 0x979);
    Check(Atlas::OreMarkerHue(L"Electrum ore") == 0x4A4);
    Check(Atlas::OreMarkerHue(L"Stables") == 0);
    CheckOreClusters();

    std::vector<uint16_t> east, west, padded, tight;
    Check(Atlas::FitMarkerArt(0x0C0B, Sign(1), 24, 48, 24, east));
    Check(Atlas::FitMarkerArt(0x0C0C, Sign(-1), 24, 48, 24, west));
    Check(east == west);
    Check(east.size() == 24 * 24);
    Check(east.front() == 0 && east.back() == 0);
    Check(std::find(east.begin(), east.end(), 0xFFFF) != east.end());
    Check(std::find(east.begin(), east.end(), 0xF123) != east.end());
    Check(std::find(east.begin(), east.end(), 0x8421) != east.end());

    std::vector<uint16_t> item(8 * 40);
    for (int y = 10; y < 14; ++y)
    {
        item[y * 8 + 2] = 0x8FFF;
        item[y * 8 + 3] = 0x8FFF;
    }
    Check(Atlas::FitMarkerArt(0x1BDD, item, 8, 40, 24, padded));
    Check(Atlas::FitMarkerArt(0x1BDD, std::vector<uint16_t>(8, 0x8FFF), 2, 4, 24, tight));
    Check(padded == tight);
    Check(!Atlas::FitMarkerArt(0x1BDD, {}, 8, 40, 24, tight));
    std::cout << "Atlas marker art fixtures passed\n";
}
