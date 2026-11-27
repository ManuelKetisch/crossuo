// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2020 Danny Angelo Carminati Grein

#pragma once

#include <stdint.h>
#include <vector>
#include <deque>

struct CRenderTexture;

struct CSprite
{
    // LOCKED strictly to logical 1x UO pixels (ADR-003 §3.3):
    // world layout, cull rects, animation centers/bands, and m_HitMap stay 100% in logical space.
    int16_t Width = 0;
    int16_t Height = 0;
    int PhysicalWidth = 0;
    int PhysicalHeight = 0;
    float TexScale = 1.0f; // 1.0f (stock), 2.0f (2x HD), 4.0f (4x HD)
    int16_t ImageOffsetX = 0;
    int16_t ImageOffsetY = 0;
    int16_t ImageWidth = 0;
    int16_t ImageHeight = 0;
    std::vector<bool> m_HitMap;
    CRenderTexture *Texture = nullptr;

    void LoadSprite16(int width, int height, uint16_t *pixels, bool skipHitMask = false);
    void LoadSprite32(int width, int height, uint32_t *pixels, bool skipHitMask = false);

    // Logical-size-locked 2x/4x RGBA8 HD upload (ADR-003 §3.3):
    // Locks Width/Height to logical 1x UO pixels, stores PhysicalWidth/Height & TexScale,
    // downsamples alpha into logical Width x Height m_HitMap, and uploads into tiered HD arrays
    // (or standalone RGBA8 2D fallback).
    void LoadSprite32HD(
        int physicalWidth,
        int physicalHeight,
        const uint32_t *rgbaPixels,
        float texScale,
        int logicalWidth = 0,
        int logicalHeight = 0,
        bool skipHitMask = false,
        bool uploadToTieredArray = true);

    // Attaches logical/physical HD metadata (used by MOD-032 compressed KTX2 uploads).
    void AttachHDMetadata(
        int logicalWidth,
        int logicalHeight,
        int physicalWidth,
        int physicalHeight,
        float texScale);

    // Downsamples RGBA8 alpha (high byte A in 0xAABBGGRR) into logicalW x logicalH m_HitMap.
    void BuildHitMaskDownsampled(
        int logicalW,
        int logicalH,
        int physicalW,
        int physicalH,
        const uint32_t *rgbaPixels);

    static float SanitizeTexScale(float texScale);
    static void ComputeLogicalSize(
        int physicalW,
        int physicalH,
        float texScale,
        int &outLogicalW,
        int &outLogicalH);

    virtual void Clear();
    virtual bool Select(int x, int y, bool pixelCheck = true);
    virtual bool TestHit(int x, int y, bool pixelCheck = true);

    template <typename T>
    void Init(int width, int height, T *pixels, bool skipHitMask);

    template <typename T>
    void BuildHitMask(int w, int h, T *pixels);

    CSprite() = default;
    virtual ~CSprite() { Clear(); };
};

struct WEB_LINK_RECT
{
    uint16_t LinkID;
    int StartX;
    int StartY;
    int EndX;
    int EndY;
};

struct CTextSprite : public CSprite
{
    int LinesCount = 0;
    virtual bool Empty() { return LinesCount == 0; }

    void Init(int width, int height, uint32_t *pixels, bool skipHitMask = false);

    virtual void Clear() override
    {
        LinesCount = 0;
        CSprite::Clear();
    }

    virtual void Draw(int x, int y, bool checktrans = false);
    void Draw_Tooltip(int x, int y, int width, int height);

    virtual void ClearWebLink() {}
    virtual void AddWebLink(WEB_LINK_RECT &) {}
    virtual uint16_t WebLinkUnderMouse(int, int) { return 0; }

    CTextSprite() = default;
    virtual ~CTextSprite() override { Clear(); };
};

struct CHTMLText : public CTextSprite
{
    std::deque<WEB_LINK_RECT> m_WebLinkRect;

    virtual uint16_t WebLinkUnderMouse(int x, int y) override;

    virtual void ClearWebLink() override { m_WebLinkRect.clear(); }
    virtual void AddWebLink(WEB_LINK_RECT &wl) override { m_WebLinkRect.push_back(wl); }

    CHTMLText() = default;
    virtual ~CHTMLText() override { m_WebLinkRect.clear(); }
};
