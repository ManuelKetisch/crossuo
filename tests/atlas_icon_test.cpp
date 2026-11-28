// SPDX-License-Identifier: AGPL-3.0-or-later

#include "Gumps/AtlasIconFile.h"

#define STB_IMAGE_IMPLEMENTATION
#include <external/gfx/stb_image.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>

namespace
{
void Check(bool condition)
{
    if (!condition)
    {
        std::cerr << "Atlas icon fixture failed\n";
        std::exit(1);
    }
}

// A 2x2 indexed DIB. White occupies the top left and the bottom right is transparent.
std::vector<uint8_t> IndexedImage(bool cursor)
{
    std::vector<uint8_t> file(22 + 40 + 8 + 8 + 8);
    file[2] = cursor ? 2 : 1;
    file[4] = 1;
    file[6] = file[7] = 2;
    file[10] = cursor ? 0 : 1;
    file[12] = 1;
    file[14] = 64;
    file[18] = 22;
    auto *dib = file.data() + 22;
    dib[0] = 40;
    dib[4] = 2;
    dib[8] = 4;
    dib[12] = dib[14] = 1;
    dib[44] = dib[45] = dib[46] = 255;
    dib[52] = 0x80;
    dib[56] = 0x40;
    return file;
}
}

int main()
{
    Atlas::IconImage icon;
    auto file = IndexedImage(true);
    Check(Atlas::DecodeIcon(file.data(), file.size(), icon));
    Check(icon.Width == 2 && icon.Height == 2 && icon.HotX == 0 && icon.HotY == 1);
    Check(icon.Pixels[0] == 255 && icon.Pixels[3] == 255 && icon.Pixels[15] == 0);

    file = IndexedImage(false);
    Check(Atlas::DecodeIcon(file.data(), file.size(), icon));
    Check(icon.HotX == 1 && icon.HotY == 1);

    for (size_t length = 0; length < file.size(); ++length)
    {
        Check(!Atlas::DecodeIcon(file.data(), length, icon));
    }
    file[21] = 0xff;
    Check(!Atlas::DecodeIcon(file.data(), file.size(), icon));
    std::cout << "Atlas icon and cursor fixtures passed\n";
}
