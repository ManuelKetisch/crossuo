// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#pragma once

#include "Sprite.h"
struct CIndexObject;

// FIXME: C
struct UOFileReader
{
    UOFileReader() = default;
    ~UOFileReader() = default;

    std::vector<uint16_t> GetGumpPixels(CIndexObject &io);
    CSprite *ReadGump(CIndexObject &io, uint16_t graphic);
    // disk replacements (ExternalImages / HD packs): the index gate consults
    // these via O(1) ArtPackManifest lookups (0 stat() syscalls on miss)
    bool HasGumpReplacement(uint16_t id) const;
    bool HasArtReplacement(uint16_t id, bool run) const;
    bool HasTextureReplacement(uint16_t id) const;
    bool HasLightReplacement(uint16_t id) const;
    // Art block pixels: the reference decoder (block selection, RLE rows,
    // bounds handling). `applyTileFilters` is false for read-only consumers
    // such as the asset viewer, which must see the stored art rather than the
    // game's stump/cave substitution.
    std::vector<uint16_t> GetArtPixels(
        uint16_t id,
        CIndexObject &io,
        bool run,
        short &width,
        short &height,
        bool applyTileFilters = true);
    CSprite *ReadArt(uint16_t id, CIndexObject &io, bool run);
    CSprite *ReadTexture(uint16_t id, CIndexObject &io);
    CSprite *ReadLight(uint16_t id, CIndexObject &io);
};

extern UOFileReader g_UOFileReader;
