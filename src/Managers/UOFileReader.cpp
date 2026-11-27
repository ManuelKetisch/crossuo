// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#include <algorithm>
#include <cstdint>
#include "UOFileReader.h"
#include <vector>
#include <xuocore/vfs.h>
#include "ColorManager.h"
#include <common/logging/logging.h>
#include <xuocore/uodata.h>
#include <xuocore/uodata_reader.h> // uo_art_pixels, uo_gump_pixels
#include <xuocore/uodata_color.h>
#include "../CrossUO.h"
#include "../ArtReplacer.h"
#include "../StumpsData.h"
#include "../Sprite.h"
#include "../Renderer/RenderAPI.h"
#include "../Renderer/RenderTexture.h"
#include "xuocore/mulstruct.h"

UOFileReader g_UOFileReader;

namespace
{

void FillMipUploadArray(
    const std::vector<ArtReplacerHDMip> &src, std::vector<HDMipLevelUpload> &dst)
{
    dst.resize(src.size());
    for (size_t i = 0; i < src.size(); ++i)
    {
        dst[i].width = src[i].width;
        dst[i].height = src[i].height;
        dst[i].paddedWidth = src[i].paddedWidth;
        dst[i].paddedHeight = src[i].paddedHeight;
        dst[i].data = src[i].bytes.empty() ? nullptr : src[i].bytes.data();
        dst[i].dataSize = uint32_t(src[i].bytes.size());
    }
}

// Uploads an HD replacement asset (KTX2 compressed mips or 32bpp RGBA8 + optional
// _n/_e sidecars) into MOD-031's tiered 3-array buckets (or budgeted standalone 2D)
// while locking CSprite::Width/Height strictly to logical 1x UO pixels (ADR-003 §3.3).
CSprite *LoadHDSpriteReplacement(
    int kind,
    uint16_t id,
    int expectedLogicalW,
    int expectedLogicalH,
    bool skipHitMask,
    bool computeContentBounds)
{
    if (!art_replacer_is_hd_asset(kind, id))
    {
        return nullptr;
    }

    ArtReplacerHDAsset asset;
    if (!art_replacer_decode_hd_asset(
            kind, id, expectedLogicalW, expectedLogicalH, !skipHitMask, asset))
    {
        return nullptr;
    }

    std::vector<HDMipLevelUpload> albedoMips;
    std::vector<HDMipLevelUpload> normalMips;
    std::vector<HDMipLevelUpload> emissiveMips;
    FillMipUploadArray(asset.albedoMips, albedoMips);
    if (asset.hasNormal)
    {
        FillMipUploadArray(asset.normalMips, normalMips);
    }
    if (asset.hasEmissive)
    {
        FillMipUploadArray(asset.emissiveMips, emissiveMips);
    }
    if (albedoMips.empty())
    {
        return nullptr;
    }

    HDArrayUploadDesc desc = {};
    desc.logicalWidth = uint32_t(asset.logicalWidth);
    desc.logicalHeight = uint32_t(asset.logicalHeight);
    desc.physicalWidth = uint32_t(asset.physicalWidth);
    desc.physicalHeight = uint32_t(asset.physicalHeight);
    desc.texScale = asset.texScale;
    desc.compressed = asset.compressed;
    desc.internalFormatAlbedo = asset.internalFormatAlbedo;
    desc.internalFormatNormal = asset.internalFormatNormal;
    desc.internalFormatEmissive = asset.internalFormatEmissive;
    desc.mipCount = uint32_t(albedoMips.size());
    desc.albedoMips = albedoMips.data();
    desc.normalMips = normalMips.empty() ? nullptr : normalMips.data();
    desc.emissiveMips = emissiveMips.empty() ? nullptr : emissiveMips.data();

    auto *spr = new CSprite();
    spr->Texture = new CRenderTexture();
    if (!spr->Texture->UploadHD(desc, true))
    {
        delete spr;
        return nullptr;
    }

    spr->AttachHDMetadata(
        asset.logicalWidth,
        asset.logicalHeight,
        asset.physicalWidth,
        asset.physicalHeight,
        asset.texScale);

    if (!skipHitMask && !asset.albedoRgbaForHitMap.empty())
    {
        spr->BuildHitMaskDownsampled(
            asset.logicalWidth,
            asset.logicalHeight,
            asset.physicalWidth,
            asset.physicalHeight,
            asset.albedoRgbaForHitMap.data());
    }
    else
    {
        spr->m_HitMap.clear();
    }

    if (computeContentBounds)
    {
        int minX = spr->Width;
        int minY = spr->Height;
        int maxX = 0;
        int maxY = 0;
        bool anyOpaque = false;
        if (!spr->m_HitMap.empty() && spr->Width > 0 && spr->Height > 0)
        {
            for (int y = 0; y < spr->Height; ++y)
            {
                const size_t row = size_t(y) * size_t(spr->Width);
                for (int x = 0; x < spr->Width; ++x)
                {
                    if (spr->m_HitMap[row + size_t(x)])
                    {
                        minX = std::min(minX, x);
                        maxX = std::max(maxX, x);
                        minY = std::min(minY, y);
                        maxY = std::max(maxY, y);
                        anyOpaque = true;
                    }
                }
            }
        }
        if (anyOpaque)
        {
            spr->ImageOffsetX = int16_t(minX);
            spr->ImageOffsetY = int16_t(minY);
            spr->ImageWidth = int16_t(maxX - minX);
            spr->ImageHeight = int16_t(maxY - minY);
        }
        else
        {
            spr->ImageOffsetX = 0;
            spr->ImageOffsetY = 0;
            spr->ImageWidth = spr->Width;
            spr->ImageHeight = spr->Height;
        }
    }
    else
    {
        spr->ImageOffsetX = 0;
        spr->ImageOffsetY = 0;
        spr->ImageWidth = spr->Width;
        spr->ImageHeight = spr->Height;
    }

    return spr;
}

} // namespace

std::vector<uint16_t> UOFileReader::GetGumpPixels(CIndexObject &io)
{
    // the shared xuocore walk (the standalone asset viewer calls this same
    // function): uop and mul layouts, dimensions cached on the index entry
    return uo_gump_pixels(io);
}

bool UOFileReader::HasGumpReplacement(uint16_t id) const
{
    return art_replacer_has(ART_REPLACER_GUMP, id);
}

bool UOFileReader::HasArtReplacement(uint16_t id, bool run) const
{
    return art_replacer_has(run ? ART_REPLACER_ART : ART_REPLACER_LAND, id);
}

bool UOFileReader::HasTextureReplacement(uint16_t id) const
{
    return art_replacer_has(ART_REPLACER_TEXMAP, id);
}

bool UOFileReader::HasLightReplacement(uint16_t id) const
{
    return art_replacer_has(ART_REPLACER_LIGHT, id);
}

CSprite *UOFileReader::ReadGump(CIndexObject &io, uint16_t graphic)
{
    {
        if (CSprite *hdSpr = LoadHDSpriteReplacement(
                ART_REPLACER_GUMP, graphic, io.Width, io.Height, false, false))
        {
            io.Width = hdSpr->Width;
            io.Height = hdSpr->Height;
            return hdSpr;
        }
        // a disk replacement shadows the mul/uop data entirely: the png's
        // dimensions become the index dimensions so every dimension consumer
        // (GetGumpDimension, layout) tracks the replacement
        short width = 0;
        short height = 0;
        std::vector<uint16_t> replacement;
        if (art_replacer_pixels(ART_REPLACER_GUMP, graphic, replacement, width, height))
        {
            auto *spr = new CSprite();
            spr->LoadSprite16(width, height, replacement.data());
            io.Width = width;
            io.Height = height;
            return spr;
        }
    }
    std::vector<uint16_t> pixels = GetGumpPixels(io);
    if (pixels.empty())
    {
        return nullptr;
    }
    auto *spr = new CSprite();
    spr->LoadSprite16(io.Width, io.Height, pixels.data());
    return spr;
}

namespace
{
// the game's own art substitutions, handed to the shared parser: trees are
// drawn from the pre-rendered stump tiles and cave floors are darkened. Both
// read client globals that xuocore does not own, so they live here.
bool ArtTreeTile(uint16_t id, bool &stump, short &width, short &height, const uint16_t *&pixels)
{
    int stumpIndex = 0;
    if (!g_Game.IsTreeTile(id, stumpIndex))
    {
        return false;
    }
    stump = true;
    if (stumpIndex == g_StumpHatchedID)
    {
        width = g_StumpHatchedWidth;
        height = g_StumpHatchedHeight;
        pixels = (const uint16_t *)g_StumpHatched;
    }
    else
    {
        width = g_StumpWidth;
        height = g_StumpHeight;
        pixels = (const uint16_t *)g_Stump;
    }
    return true;
}

bool ArtCaveTile(uint16_t id)
{
    return g_Game.IsCaveTile(id);
}

const UoArtFilters s_ArtFilters = {ArtTreeTile, ArtCaveTile};
} // namespace

std::vector<uint16_t> UOFileReader::GetArtPixels(
    uint16_t id,
    CIndexObject &io,
    bool run,
    short &width,
    short &height,
    bool applyTileFilters)
{
    // the shared parser (xuocore) does the decoding; the game-only tile
    // substitutions are injected, and the standalone asset viewer calls the
    // same function without them
    return uo_art_pixels(id, io, run, width, height, applyTileFilters ? &s_ArtFilters : nullptr);
}

CSprite *UOFileReader::ReadArt(uint16_t id, CIndexObject &io, bool run)
{
    {
        const int replKind = run ? ART_REPLACER_ART : ART_REPLACER_LAND;
        const int logicalHintW = run ? 0 : 44;
        const int logicalHintH = run ? 0 : 44;
        if (CSprite *hdSpr =
                LoadHDSpriteReplacement(replKind, id, logicalHintW, logicalHintH, false, run))
        {
            if (!run)
            {
                ((CIndexObjectLand *)&io)->AllBlack = false;
            }
            return hdSpr;
        }
        // replacement art/land: world art keeps the same layout contract as
        // the native path (full-content bounds), land replacements load at
        // the png's own size (the diamond draw maps the whole surface) and
        // mark the land entry non-black
        short width = 0;
        short height = 0;
        std::vector<uint16_t> replacement;
        if (art_replacer_pixels(replKind, id, replacement, width, height))
        {
            auto *spr = new CSprite();
            spr->ImageOffsetX = 0;
            spr->ImageOffsetY = 0;
            spr->ImageWidth = width;
            spr->ImageHeight = height;
            if (!run)
            {
                ((CIndexObjectLand *)&io)->AllBlack = false;
            }
            spr->LoadSprite16(width, height, replacement.data());
            return spr;
        }
    }
    int16_t width = 0;
    int16_t height = 0;
    std::vector<uint16_t> pixels = GetArtPixels(id, io, run, width, height);
    if (pixels.empty())
    {
        return nullptr;
    }
    int minX = width;
    int minY = height;
    int maxX = 0;
    int maxY = 0;
    if (!run)
    {
        maxX = 44;
        maxY = 44;
        bool allBlack = true;
        {
            int pos = 0;
            for (int i = 0; i < 44; i++)
            {
                for (int j = 0; j < 44; j++)
                {
                    if (pixels[pos++] != 0u)
                    {
                        i = 44;
                        allBlack = false;
                        break;
                    }
                }
            }
        }

        ((CIndexObjectLand *)&io)->AllBlack = allBlack;
        if (allBlack)
        {
            for (int i = 0; i < 22; i++)
            {
                const int start = (22 - ((int)i + 1));
                int pos = (int)i * 44 + start;
                const int end = start + ((int)i + 1) * 2;
                for (int j = start; j < end; j++)
                {
                    pixels[pos++] = 0x8000;
                }
            }

            for (int i = 0; i < 22; i++)
            {
                int pos = ((int)i + 22) * 44 + (int)i;
                const int end = (int)i + (22 - (int)i) * 2;
                for (int j = i; j < end; j++)
                {
                    pixels[pos++] = 0x8000;
                }
            }
        }
    }
    else
    {
        int pos = 0;
        for (int y = 0; y < height; y++)
        {
            for (int x = 0; x < width; x++)
            {
                if (pixels[pos++] != 0u)
                {
                    minX = std::min(minX, int(x));
                    maxX = std::max(maxX, int(x));
                    minY = std::min(minY, int(y));
                    maxY = std::max(maxY, int(y));
                }
            }
        }
    }

    auto *spr = new CSprite();
    spr->ImageOffsetX = minX;
    spr->ImageOffsetY = minY;
    spr->ImageWidth = maxX - minX;
    spr->ImageHeight = maxY - minY;
    spr->LoadSprite16(width, height, pixels.data());
    return spr;
}

CSprite *UOFileReader::ReadTexture(uint16_t id, CIndexObject &io)
{
    {
        const int hintDim = (io.DataSize == 0x8000) ? 128 : 64;
        if (CSprite *hdSpr =
                LoadHDSpriteReplacement(ART_REPLACER_TEXMAP, id, hintDim, hintDim, true, false))
        {
            return hdSpr;
        }
        short replW = 0;
        short replH = 0;
        std::vector<uint16_t> replacement;
        if (art_replacer_pixels(ART_REPLACER_TEXMAP, id, replacement, replW, replH))
        {
            auto *spr = new CSprite();
            spr->LoadSprite16(replW, replH, replacement.data(), true);
            return spr;
        }
    }
    uint16_t color = io.Color;
    uint16_t w = 64;
    uint16_t h = 64;
    if (io.DataSize == 0x2000)
    {
        w = 64;
        h = 64;
    }
    else if (io.DataSize == 0x8000)
    {
        w = 128;
        h = 128;
    }
    else
    {
        Warning(Data, "UOFileReader::ReadTexture bad data size: %d", io.DataSize);
        return nullptr;
    }

    std::vector<uint16_t> pixels(w * h);
    uint16_t *P = (uint16_t *)io.Address;
#if defined(XUO_EMSC)
    std::shared_ptr<std::vector<uint8_t>> texBlock;
    if (vfs_stream_texmaps_windowed())
    {
        // stream-file lane: texmaps.mul is streamable metadata and not
        // materialized - the index entry holds the relative offset; resolve
        // the bytes as a registry window (null while cold: skip like missing
        // data)
        const uint8_t *window = vfs_stream_read_texmaps(size_t(io.Address), io.DataSize);
        if (window == nullptr)
        {
            return nullptr;
        }
        P = (uint16_t *)window;
    }
    else if (g_FileManager.m_TextureMul.FileBacked && g_FileManager.m_TextureMul.Loaded())
    {
        // file-backed texmaps.mul: read the texture through the windowed
        // reader (io.Address is the payload's file offset)
        texBlock = std::make_shared<std::vector<uint8_t>>(io.DataSize, 0);
        g_FileManager.m_TextureMul.Seek(io.Address);
        g_FileManager.m_TextureMul.ReadDataLE(texBlock->data(), io.DataSize);
        P = (uint16_t *)texBlock->data();
    }
    else
    {
        return nullptr; // no lane and no file: nothing to read (web)
    }
#endif
    for (int i = 0; i < h; i++)
    {
        int pos = (int)i * w;
        for (int j = 0; j < w; j++)
        {
            uint16_t val = *P++;
            if (color != 0u)
            {
                val = uo_hue_get_color16(val, color);
            }
            pixels[pos + j] = 0x8000 | val;
        }
    }

    const bool skipHitMask = true;
    auto *spr = new CSprite();
    spr->LoadSprite16(w, h, pixels.data(), skipHitMask);
    return spr;
}

CSprite *UOFileReader::ReadLight(uint16_t id, CIndexObject &io)
{
    {
        if (CSprite *hdSpr = LoadHDSpriteReplacement(
                ART_REPLACER_LIGHT, id, io.Width, io.Height, true, false))
        {
            return hdSpr;
        }
        short replW = 0;
        short replH = 0;
        std::vector<uint16_t> replacement;
        if (art_replacer_pixels(ART_REPLACER_LIGHT, id, replacement, replW, replH))
        {
            auto *spr = new CSprite();
            spr->LoadSprite16(replW, replH, replacement.data(), true);
            return spr;
        }
    }
    std::vector<uint16_t> pixels(io.Width * io.Height);
#if defined(XUO_EMSC)
    std::vector<uint8_t> lightBlock;
    const uint8_t *lightData = nullptr;
    if (g_FileManager.m_LightMul.FileBacked && g_FileManager.m_LightMul.Loaded())
    {
        // web: file-backed light.mul - read through the windowed reader
        // (io.Address is the payload's file offset)
        const uint32_t bytes = uint32_t(io.Width * io.Height);
        lightBlock.resize(bytes);
        g_FileManager.m_LightMul.Seek(io.Address);
        g_FileManager.m_LightMul.ReadDataLE(lightBlock.data(), bytes);
        lightData = lightBlock.data();
    }
    else
    {
        lightData = reinterpret_cast<const uint8_t *>(io.Address);
    }
    const uint8_t *p = lightData;
#else
    uint8_t *p = (uint8_t *)io.Address;
#endif
    for (int i = 0; i < io.Height; i++)
    {
        int pos = (int)i * io.Width;
        for (int j = 0; j < io.Width; j++)
        {
            uint16_t val = (*p << 10) | (*p << 5) | *p;
            p++;
            pixels[pos + j] = (val != 0u ? 0x8000 : 0) | val;
        }
    }

    const bool skipHitMask = true;
    auto *spr = new CSprite();
    spr->LoadSprite16(io.Width, io.Height, pixels.data(), skipHitMask);
    return spr;
}
