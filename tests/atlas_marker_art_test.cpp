// SPDX-License-Identifier: AGPL-3.0-or-later
#include "Gumps/AtlasMarkerArt.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>

namespace
{
using Atlas::BankResource;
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
    Check(ResourceBankCenter(800, 8) == 804 && ResourceBankCenter(807, 8) == 804 && ResourceBankCenter(808, 8) == 812);

    const std::wstring iron = L"Iron ore", copper = L"Copper ore (harvested)", gold = L"Gold ore",
                      unknown = L"Iron ore (unidentified metal)", platinum = L"Platinum ore";
    std::vector<ProjectedResourceBank> banks = {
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
            const float x = float(ResourceBankCenter(bank.X, 8) - 804) / scale;
            const float y = float(ResourceBankCenter(bank.Y, 8) - 900) / scale;
            bank.ScreenX = shift + (rotated ? x - y : x);
            bank.ScreenY = shift + (rotated ? x + y : y);
        }
    };

    // This group crosses the grid used for neighbor lookup. Pan without changing its contents.
    for (const float shift : { -2.0f, 23.0f })
    {
        project(1.0f, shift, false);
        const auto groups = GroupResourceBanks(banks, BankResource::Ore, 24, false);
        Check(groups.size() == 2 && groups[0].Banks.size() == 4 && groups[1].Banks.size() == 1);
        Check(ResourceMarkerHue(BankResource::Ore, banks[groups[0].Featured].Label) == 0x482);
        Check(DescribeResourceCluster(groups[0], banks, BankResource::Ore, false) ==
            L"4 ore banks\n1 x Platinum ore\n1 x Gold ore\n1 x Iron ore\n1 x Iron ore (unidentified metal)");
    }

    // Adjacent bank centers are 32 pixels apart at maximum zoom, even when harvested tiles touch.
    for (const bool rotated : { false, true })
    {
        project(0.25f, 0.0f, rotated);
        const auto groups = GroupResourceBanks(banks, BankResource::Ore, 24, false);
        Check(groups.size() == 5);
        Check(std::all_of(groups.begin(), groups.end(), [](const auto &group) { return group.Banks.size() == 1; }));
        Check(std::any_of(groups.begin(), groups.end(), [&](const auto &group) {
            const auto &marker = banks[group.Featured];
            return marker.X == 808 && marker.Y == 903 && ResourceMarkerHue(BankResource::Ore, marker.Label) == 0x8A5;
        }));
    }
}
void CheckWoodClusters()
{
    using namespace Atlas;
    const auto grid = ResourceBankGrid(BankResource::Wood);
    Check(grid.Width == 4 && grid.Height == 3);
    Check(ResourceBankCenter(899, grid.Height) == 898 && ResourceBankCenter(900, grid.Height) == 901);
    const std::wstring oak = L"Oak logs", ash = L"Ash logs", pine = L"Pine logs (harvested)",
                      unfamiliar = L"Wood (unidentified wood)", petrified = L"Petrified logs";
    Check(ResourceMarkerHue(BankResource::Wood, pine) == 0x715);
    Check(ResourceMarkerHue(BankResource::Wood, oak) == 0x7DA);
    Check(ResourceMarkerHue(BankResource::Wood, petrified) == 0x835);
    Check(ResourceMarkerHue(BankResource::Wood, unfamiliar) == 0);
    std::vector<ProjectedResourceBank> banks = {
        { 800, 900, 2, 1, oak }, { 803, 902, 2, 1, pine },
        { 804, 900, 6, 1, ash }, { 800, 903, 2, 4, unfamiliar },
    };
    const auto group = GroupResourceBanks(banks, BankResource::Wood, 24, true);
    Check(group.size() == 1 && group[0].Banks.size() == 3 && group[0].Featured == 0);
    Check(DescribeResourceCluster(group[0], banks, BankResource::Wood, true) ==
        L"3 wood banks\n1 x Oak logs\n1 x Ash logs\n1 x Wood (unidentified wood)");
    const auto ordinary = GroupResourceBanks(banks, BankResource::Wood, 24, false);
    Check(ordinary[0].Featured == 2);
    for (auto &bank : banks)
    {
        bank.ScreenX *= 4;
        bank.ScreenY *= 4;
    }
    const auto zoomed = GroupResourceBanks(banks, BankResource::Wood, 12, true);
    Check(zoomed.size() == 3);
    Check(ResourceMarkerHue(BankResource::Wood, banks[zoomed[0].Featured].Label) == 0x7DA);
}

}

int main()
{
    Check(Atlas::ResourceMarkerHue(BankResource::Ore, L"Iron ore") == 0);
    Check(Atlas::ResourceMarkerHue(BankResource::Ore, L"Dull Copper ore") == 0x973);
    Check(Atlas::ResourceMarkerHue(BankResource::Ore, L"Shadow Iron ore") == 0x966);
    Check(Atlas::ResourceMarkerHue(BankResource::Ore, L"Copper ore") == 0x96D);
    Check(Atlas::ResourceMarkerHue(BankResource::Ore, L"Gold ore (harvested)") == 0x8A5);
    Check(Atlas::ResourceMarkerHue(BankResource::Ore, L"Valorite ore") == 0x8AB);
    Check(Atlas::ResourceMarkerHue(BankResource::Ore, L"Excelsior Agapite ore") == 0x979);
    Check(Atlas::ResourceMarkerHue(BankResource::Ore, L"Electrum ore") == 0x4A4);
    Check(Atlas::ResourceMarkerHue(BankResource::Ore, L"Stables") == 0);
    CheckOreClusters();
    CheckWoodClusters();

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
