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
