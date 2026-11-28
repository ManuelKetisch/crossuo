// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#pragma once

#include <external/gfx/gfx.h>
#include "RenderTypes.h"

struct HDArrayUploadDesc;

struct CRenderTexture
{
    // LOCKED strictly to logical 1x UO pixel dimensions (ADR-003 §3.3).
    uint16_t Width = 0;
    uint16_t Height = 0;
    // Physical GPU texture pixel dimensions (equals Width/Height for 1x stock sprites;
    // e.g. 88x88 for 2x HD flat land tiles while Width/Height remain 44x44).
    uint16_t PhysicalWidth = 0;
    uint16_t PhysicalHeight = 0;
    float TexScale = 1.0f;
    // GLuint VertexBuffer = 0;
    // GLuint MirroredVertexBuffer = 0;
    texture_handle_t Texture = RENDER_TEXTUREHANDLE_INVALID;
    // Optional standalone 2D sidecar textures for >512px or overflow HD assets (MOD-032)
    texture_handle_t NormalTexture = RENDER_TEXTUREHANDLE_INVALID;
    texture_handle_t EmissiveTexture = RENDER_TEXTUREHANDLE_INVALID;
    // Layer inside either the stock 1x shared art texture array (ArrayTier < 0)
    // or a fixed-capacity tiered HD texture array bucket (ArrayTier in 0..2).
    // (-1 = not in any array; Texture stays the standalone sampler2D).
    // ArtU/ArtV are the unpadded UV scale inside the array layer (physicalSize / bucketSize).
    int ArrayLayer = -1;
    int8_t ArrayTier = -1;
    uint32_t ArrayGeneration = 0;
    texture_handle_t ArrayTexture = RENDER_TEXTUREHANDLE_INVALID;
    texture_handle_t NormalArrayTexture = RENDER_TEXTUREHANDLE_INVALID;
    texture_handle_t EmissiveArrayTexture = RENDER_TEXTUREHANDLE_INVALID;
    // Explicit ADR-003 material channel flags & normal-encoding mode (MOD-033):
    // true when authored _n / _e maps exist and whether _n is BC3 DXT5nm (A/G XY) vs RGB.
    bool HasNormalData = false;
    bool HasEmissiveData = false;
    bool NormalIsDxt5nm = false;
    float ArtU = 1.0f;
    float ArtV = 1.0f;
    // Unpadded UV scale for standalone 2D compressed fallback textures (>512px / overflow);
    // always 1.0f for stock 1x and unpadded 2D textures.
    float StandaloneU = 1.0f;
    float StandaloneV = 1.0f;
    uint64_t TrackedStandaloneVramBytes = 0;
    int32_t StandaloneLruIndex = -1;

    void Draw_Tooltip(int x, int y, int width, int height);
    virtual void Draw(int x, int y, bool checktrans = false);
    virtual void Draw(int x, int y, int width, int height, bool checktrans = false);
    virtual void DrawRotated(int x, int y, float angle);
    virtual void DrawTransparent(int x, int y, bool stencil = true);
    virtual void Clear();

    bool Init(
        uint32_t width,
        uint32_t height,
        TextureGPUFormat gpuFormat,
        void *pixels = nullptr,
        TextureFormat pixelsFormat = TextureFormat::TextureFormat_Unsigned_RGBA8);

    // Upload HD asset (compressed KTX2/BC3/ASTC mips or uncompressed RGBA8) into
    // tiered LRU array buckets (or budgeted standalone 2D fallback on >512px / same-frame overflow).
    bool UploadHD(const HDArrayUploadDesc &desc, bool tryTieredArray = true);
    bool UploadHDUncompressed(
        int logicalW,
        int logicalH,
        int physicalW,
        int physicalH,
        float texScale,
        const uint32_t *albedoRgba,
        const uint32_t *normalRgba = nullptr,
        const uint32_t *emissiveRgba = nullptr,
        bool tryTieredArray = true);

    bool IsHDArrayPlaced() const
    {
        return ArrayTier >= 0 && ArrayLayer >= 0 && ArrayTexture != RENDER_TEXTUREHANDLE_INVALID;
    }

    bool IsEvictedOrEmpty() const
    {
        return Texture == RENDER_TEXTUREHANDLE_INVALID && !IsHDArrayPlaced();
    }

    static inline bool IsDxt5nmNormalFormat(bool compressed, uint32_t internalFormatNormal)
    {
        // ADR-003 §3.1: GL 4.1 Core / BC3 uses DXT5nm (0x83F3 / 0x8C4F);
        // Metal ASTC 4x4 (0x93B0 / 0x93D0) and uncompressed RGBA8 use unswizzled RGB/RG.
        return compressed && (internalFormatNormal == 0x83F3u || internalFormatNormal == 0x8C4Fu);
    }

    bool HasNormalMap() const
    {
        if (IsHDArrayPlaced())
        {
            return HasNormalData && NormalArrayTexture != RENDER_TEXTUREHANDLE_INVALID;
        }
        return NormalTexture != RENDER_TEXTUREHANDLE_INVALID;
    }

    bool HasEmissiveMap() const
    {
        if (IsHDArrayPlaced())
        {
            return HasEmissiveData && EmissiveArrayTexture != RENDER_TEXTUREHANDLE_INVALID;
        }
        return EmissiveTexture != RENDER_TEXTUREHANDLE_INVALID;
    }

    bool IsNormalDxt5nm() const
    {
        return NormalIsDxt5nm;
    }

    uint8_t GetMaterialFlags() const;

    // Resolves standalone 2D _n / _e handles & flags for HD sprites drawn via direct
    // DrawQuadCmd/DrawLandTileCmd paths (e.g. >512px or overflow 2D sprites).
    static bool LookupStandaloneMaterial(
        texture_handle_t albedoTex,
        texture_handle_t &outNormalTex,
        texture_handle_t &outEmissiveTex,
        uint8_t &outFlags);

    // Per-array normal-encoding query (true = BC3 DXT5nm, false = RGBA8/ASTC RGB)
    // populated on UploadHD so PNG32/RGBA8 HD tiered arrays are never mis-decoded as DXT5nm.
    static bool IsArrayNormalDxt5nm(texture_handle_t albedoArray);
    static bool HasAnyDxt5nmArray();

    texture_handle_t GetArrayTexture() const;
    texture_handle_t GetNormalTexture() const;
    texture_handle_t GetEmissiveTexture() const;
    void TouchArraySlot();
    void TouchStandaloneSlot();
    void InvalidateHDArraySlot();

    // Advances the standalone HD LRU frame counter so textures drawn in the current frame
    // are strictly pinned against mid-frame destruction (ADR-003 §3.2).
    static void BeginFrame();

    // Hard <= 1.5 GB VRAM cap enforcement for standalone 2D HD overflow textures (>512px
    // or single-frame pin fallbacks): evicts oldest non-current-frame LRU standalone HD
    // textures before failing.
    static uint64_t EvictStandaloneHDTextures(uint64_t bytesNeeded);

    // world statics / flat land: lazily copy this sprite into the shared art
    // texture array so same-state draws merge; the layer is cached on the
    // texture (-1 = not placed, the individual texture stays the sampler)
    int ArtArrayPlace();

    CRenderTexture() = default;
    CRenderTexture(const CRenderTexture &) = delete;
    CRenderTexture &operator=(const CRenderTexture &) = delete;
    virtual ~CRenderTexture();
};
