// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CrossUO Team

// art replacer: gump/art/land/texmap/light/anim graphic replacements from
// ExternalImages/ and HD KTX2/BasisU asset packs (ADR-003, MOD-032).
// Backed by an O(1) in-memory ArtPackManifest (zero stat() syscalls per cache
// miss once built), rebuilt on init, root discovery, VFS patch-installer
// completion, and directory subtree mtime changes with native sprite eviction.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vector>

#include <common/fs.h>
#include "ArtPackManifest.h"

enum ArtReplacerKind
{
    ART_REPLACER_GUMP = ArtAssetKind_Gump,
    ART_REPLACER_ART = ArtAssetKind_Art,
    ART_REPLACER_LAND = ArtAssetKind_Land,
    ART_REPLACER_TEXMAP = ArtAssetKind_Texmap,
    ART_REPLACER_LIGHT = ArtAssetKind_Light,
    ART_REPLACER_ANIM = ArtAssetKind_Anim,
    ART_REPLACER_COUNT = ArtAssetKind_Count,
};

struct ArtReplacerHDMip
{
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t paddedWidth = 0;
    uint32_t paddedHeight = 0;
    std::vector<uint8_t> bytes;
};

// Decoded HD replacement payload ready for CRenderTexture::UploadHD (ADR-003 §3.1):
// strictly 3 logical material channels (albedo, optional _n, optional _e; NO _orm).
struct ArtReplacerHDAsset
{
    int logicalWidth = 0;
    int logicalHeight = 0;
    int physicalWidth = 0;
    int physicalHeight = 0;
    float texScale = 1.0f;
    bool compressed = false;
    uint32_t internalFormatAlbedo = 0;
    uint32_t internalFormatNormal = 0;
    uint32_t internalFormatEmissive = 0;
    std::vector<ArtReplacerHDMip> albedoMips;
    std::vector<ArtReplacerHDMip> normalMips;
    std::vector<ArtReplacerHDMip> emissiveMips;
    // Optional top-down RGBA8 base mip (0xAABBGGRR) for downsampled logical m_HitMap
    std::vector<uint32_t> albedoRgbaForHitMap;
    bool hasNormal = false;
    bool hasEmissive = false;
};

typedef void (*ArtReplacerEvictCallback)(
    int kind, uint32_t id, bool isAnimFrame, uint16_t animGraphic, void *userData);

// Records the images root (<install_dir>/ExternalImages, case-insensitive) and
// builds the initial O(1) in-memory ArtPackManifest. Idempotent.
void art_replacer_init(const fs_path &install_dir);

// Re-probes <install_dir>/ExternalImages if it was missing at init time (e.g.
// after VFS streaming/patch installation lands ExternalImages/) and rebuilds
// the manifest if found.
void art_replacer_update_root();

// Explicitly rebuilds the in-memory ArtPackManifest and fires the registered
// eviction callback for every added/modified/removed asset ID.
void art_replacer_rebuild_manifest();

// Checks recursive subtree mtime/fingerprint of ExternalImages/ (called on VFS
// patch completion and screen stage transitions). Rebuilds and evicts changed
// native sprites only when the directory tree actually changed. Returns true
// when a rebuild ran.
bool art_replacer_check_mtime();

// Monotonic manifest generation counter (increments on every rebuild).
uint64_t art_replacer_manifest_generation();

// Registers the cache eviction callback invoked whenever art_replacer_rebuild_manifest()
// detects added, modified, or removed replacements.
void art_replacer_set_evict_callback(ArtReplacerEvictCallback cb, void *userData);

// Legacy 16-bit 5551 color-key decoders (0 = transparent, 0x8000 | RGB555 opaque),
// top-down rows. Preserves 100% compatibility with LoginTheme and 1x PNG overrides.
bool art_replacer_decode(
    const fs_path &path, std::vector<uint16_t> &pixels, short &width, short &height);
bool art_replacer_decode_memory(
    const uint8_t *data, size_t size, std::vector<uint16_t> &pixels, short &width, short &height);
bool art_replacer_pixels(
    int kind, uint16_t id, std::vector<uint16_t> &pixels, short &width, short &height);

// Shared 32bpp RGBA8 image decoder (KTX2 or PNG/BMP/JPG -> 0xAABBGGRR top-down words,
// R in low byte, A in high byte) for CSprite::LoadSprite32 / HD uploads.
bool art_replacer_decode_image32(
    const fs_path &path, std::vector<uint32_t> &pixels, int &width, int &height);

// O(1) in-memory presence queries (0 stat() syscalls on both hit and miss!).
bool art_replacer_has(int kind, uint16_t id);
bool art_replacer_has_any_kind(int kind);
bool art_replacer_is_hd_asset(int kind, uint16_t id);

// Animation-frame O(1) presence & decode hooks (AnimationManager.cpp).
bool art_replacer_has_anim_frame(
    uint16_t graphic, uint8_t group, uint8_t direction, uint8_t frame);
bool art_replacer_is_anim_hd_asset(
    uint16_t graphic, uint8_t group, uint8_t direction, uint8_t frame);
bool art_replacer_anim_pixels(
    uint16_t graphic,
    uint8_t group,
    uint8_t direction,
    uint8_t frame,
    std::vector<uint16_t> &pixels,
    short &width,
    short &height);

// Decodes an HD replacement asset (KTX2/BasisU or 32bpp PNG + optional _n/_e sidecars)
// transcoded for the active GPU backend (ASTC 4x4 on Metal / SDL_GPU, BC3 + DXT5nm
// on macOS GL 4.1 Core, or RGBA8 in fallback mode).
bool art_replacer_decode_hd_asset(
    int kind,
    uint16_t id,
    int expectedLogicalW,
    int expectedLogicalH,
    bool needHitMapRgba,
    ArtReplacerHDAsset &outAsset);

bool art_replacer_decode_anim_hd_asset(
    uint16_t graphic,
    uint8_t group,
    uint8_t direction,
    uint8_t frame,
    int expectedLogicalW,
    int expectedLogicalH,
    bool needHitMapRgba,
    ArtReplacerHDAsset &outAsset);
