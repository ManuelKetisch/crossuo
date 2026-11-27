// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2020 Danny Angelo Carminati Grein

#include "Renderer/RenderTexture.h"
#include "Sprite.h"
#include "Managers/MouseManager.h"
#include "Renderer/RenderAPI.h"
#include <cmath>
#include <cstdint>
#include <limits>

float CSprite::SanitizeTexScale(float texScale)
{
    if (!(texScale >= 1.0f) || texScale > 16.0f)
    {
        return 1.0f;
    }
    return texScale;
}

void CSprite::ComputeLogicalSize(
    int physicalW, int physicalH, float texScale, int &outLogicalW, int &outLogicalH)
{
    const float scale = SanitizeTexScale(texScale);
    if (physicalW <= 0 || physicalH <= 0)
    {
        outLogicalW = 0;
        outLogicalH = 0;
        return;
    }

    long lw = std::lround(double(physicalW) / double(scale));
    long lh = std::lround(double(physicalH) / double(scale));
    if (lw < 1)
    {
        lw = 1;
    }
    if (lh < 1)
    {
        lh = 1;
    }
    const long maxLogical = long(std::numeric_limits<int16_t>::max());
    if (lw > maxLogical)
    {
        lw = maxLogical;
    }
    if (lh > maxLogical)
    {
        lh = maxLogical;
    }
    outLogicalW = int(lw);
    outLogicalH = int(lh);
}

void CSprite::LoadSprite16(int width, int height, uint16_t *pixels, bool skipHitMask)
{
    if (Texture == nullptr)
        Texture = new CRenderTexture;
    else
        Texture->Clear();
    Texture->Width = uint16_t(width);
    Texture->Height = uint16_t(height);
    Texture->PhysicalWidth = uint16_t(width);
    Texture->PhysicalHeight = uint16_t(height);
    Texture->TexScale = 1.0f;
    Texture->Texture = Render_CreateTexture2D(
        width,
        height,
        TextureGPUFormat::TextureGPUFormat_RGB5_A1,
        pixels,
        TextureFormat::TextureFormat_Unsigned_A1_BGR5);
    assert(Texture->Texture != RENDER_TEXTUREHANDLE_INVALID);
    PhysicalWidth = width;
    PhysicalHeight = height;
    TexScale = 1.0f;
    Init(width, height, pixels, skipHitMask);
}

void CSprite::LoadSprite32(int width, int height, uint32_t *pixels, bool skipHitMask)
{
    if (Texture == nullptr)
        Texture = new CRenderTexture;
    else
        Texture->Clear();
    Texture->Width = uint16_t(width);
    Texture->Height = uint16_t(height);
    Texture->PhysicalWidth = uint16_t(width);
    Texture->PhysicalHeight = uint16_t(height);
    Texture->TexScale = 1.0f;
    Texture->Texture = Render_CreateTexture2D(
        width,
        height,
        TextureGPUFormat::TextureGPUFormat_RGBA4,
        pixels,
        TextureFormat::TextureFormat_Unsigned_RGBA8);
    assert(Texture->Texture != RENDER_TEXTUREHANDLE_INVALID);
    PhysicalWidth = width;
    PhysicalHeight = height;
    TexScale = 1.0f;
    Init(width, height, pixels, skipHitMask);
}

void CSprite::LoadSprite32HD(
    int physicalWidth,
    int physicalHeight,
    const uint32_t *rgbaPixels,
    float texScale,
    int logicalWidth,
    int logicalHeight,
    bool skipHitMask,
    bool uploadToTieredArray)
{
    const float safeScale = SanitizeTexScale(texScale);
    int resolvedLogicalW = logicalWidth;
    int resolvedLogicalH = logicalHeight;
    if (resolvedLogicalW <= 0 || resolvedLogicalH <= 0)
    {
        ComputeLogicalSize(
            physicalWidth, physicalHeight, safeScale, resolvedLogicalW, resolvedLogicalH);
    }

    if (resolvedLogicalW <= 0 || resolvedLogicalH <= 0 || physicalWidth <= 0 || physicalHeight <= 0)
    {
        return;
    }

    if (Texture == nullptr)
    {
        Texture = new CRenderTexture;
    }

    const bool uploaded = Texture->UploadHDUncompressed(
        resolvedLogicalW,
        resolvedLogicalH,
        physicalWidth,
        physicalHeight,
        safeScale,
        rgbaPixels,
        nullptr,
        nullptr,
        uploadToTieredArray);
    if (!uploaded)
    {
        Clear();
        return;
    }

    AttachHDMetadata(resolvedLogicalW, resolvedLogicalH, physicalWidth, physicalHeight, safeScale);

    if (!skipHitMask && rgbaPixels != nullptr)
    {
        BuildHitMaskDownsampled(
            resolvedLogicalW, resolvedLogicalH, physicalWidth, physicalHeight, rgbaPixels);
    }
    else
    {
        m_HitMap.clear();
    }
}

void CSprite::AttachHDMetadata(
    int logicalWidth, int logicalHeight, int physicalWidth, int physicalHeight, float texScale)
{
    const float safeScale = SanitizeTexScale(texScale);
    const int maxLogical = int(std::numeric_limits<int16_t>::max());
    const int clampedW = (logicalWidth < 0) ? 0 : ((logicalWidth > maxLogical) ? maxLogical : logicalWidth);
    const int clampedH = (logicalHeight < 0) ? 0 : ((logicalHeight > maxLogical) ? maxLogical : logicalHeight);

    Width = int16_t(clampedW);
    Height = int16_t(clampedH);
    PhysicalWidth = (physicalWidth > 0) ? physicalWidth : clampedW;
    PhysicalHeight = (physicalHeight > 0) ? physicalHeight : clampedH;
    TexScale = safeScale;

    if (Texture != nullptr)
    {
        Texture->Width = uint16_t(clampedW);
        Texture->Height = uint16_t(clampedH);
        Texture->PhysicalWidth =
            uint16_t((PhysicalWidth > 0xffff) ? 0xffff : PhysicalWidth);
        Texture->PhysicalHeight =
            uint16_t((PhysicalHeight > 0xffff) ? 0xffff : PhysicalHeight);
        Texture->TexScale = safeScale;
    }
}

void CSprite::BuildHitMaskDownsampled(
    int logicalW, int logicalH, int physicalW, int physicalH, const uint32_t *rgbaPixels)
{
    if (logicalW <= 0 || logicalH <= 0 || physicalW <= 0 || physicalH <= 0 || rgbaPixels == nullptr)
    {
        m_HitMap.clear();
        return;
    }

    m_HitMap.assign(size_t(logicalW) * size_t(logicalH), false);
    for (int ly = 0; ly < logicalH; ++ly)
    {
        const int py0 = (ly * physicalH) / logicalH;
        int py1 = ((ly + 1) * physicalH) / logicalH;
        if (py1 <= py0)
        {
            py1 = py0 + 1;
        }
        if (py1 > physicalH)
        {
            py1 = physicalH;
        }

        for (int lx = 0; lx < logicalW; ++lx)
        {
            const int px0 = (lx * physicalW) / logicalW;
            int px1 = ((lx + 1) * physicalW) / logicalW;
            if (px1 <= px0)
            {
                px1 = px0 + 1;
            }
            if (px1 > physicalW)
            {
                px1 = physicalW;
            }

            bool hit = false;
            for (int py = py0; py < py1 && !hit; ++py)
            {
                const uint32_t *row = rgbaPixels + size_t(py) * size_t(physicalW);
                for (int px = px0; px < px1; ++px)
                {
                    // High byte is alpha in RGBA8 (0xAABBGGRR)
                    if ((row[px] & 0xFF000000u) != 0u)
                    {
                        hit = true;
                        break;
                    }
                }
            }
            m_HitMap[size_t(ly) * size_t(logicalW) + size_t(lx)] = hit;
        }
    }
}

template <typename T>
void CSprite::Init(int width, int height, T *pixels, bool skipHitMask)
{
    Width = int16_t(width);
    Height = int16_t(height);
    if (PhysicalWidth <= 0)
    {
        PhysicalWidth = width;
    }
    if (PhysicalHeight <= 0)
    {
        PhysicalHeight = height;
    }
    if (!skipHitMask)
    {
        BuildHitMask(width, height, pixels);
    }
}

void CSprite::Clear()
{
    if (Texture)
    {
        delete Texture;
        Texture = nullptr;
    }
    Width = 0;
    Height = 0;
    PhysicalWidth = 0;
    PhysicalHeight = 0;
    TexScale = 1.0f;
    ImageOffsetX = 0;
    ImageOffsetY = 0;
    ImageWidth = 0;
    ImageHeight = 0;
    m_HitMap.clear();
}

bool CSprite::Select(int x, int y, bool pixelCheck)
{
    x = g_MouseManager.Position.X - x;
    y = g_MouseManager.Position.Y - y;
    return TestHit(x, y, pixelCheck);
}

bool CSprite::TestHit(int x, int y, bool pixelCheck)
{
    if (Width > 0 && Height > 0 && x >= 0 && y >= 0 && x < Width && y < Height)
    {
        if (!pixelCheck)
        {
            return true;
        }

        const size_t pos = size_t(y) * size_t(Width) + size_t(x);
        if (pos < m_HitMap.size())
        {
            return m_HitMap[pos];
        }
    }

    return false;
}

template <typename T>
void CSprite::BuildHitMask(int w, int h, T *pixels)
{
    if (w <= 0 || h <= 0 || pixels == nullptr)
    {
        m_HitMap.clear();
        return;
    }
    m_HitMap.resize(size_t(w) * size_t(h));
    size_t pos = 0;
    for (int y = 0; y < h; y++)
    {
        for (int x = 0; x < w; x++)
        {
            m_HitMap[pos] = (pixels[pos] != 0);
            pos++;
        }
    }
}

template void CSprite::BuildHitMask<uint16_t>(int w, int h, uint16_t *pixels);
template void CSprite::BuildHitMask<uint32_t>(int w, int h, uint32_t *pixels);
template void CSprite::Init<uint16_t>(int width, int height, uint16_t *pixels, bool skipHitMask);
template void CSprite::Init<uint32_t>(int width, int height, uint32_t *pixels, bool skipHitMask);

void CTextSprite::Init(int width, int height, uint32_t *pixels, bool skipHitMask)
{
    if (Texture == nullptr)
        Texture = new CRenderTexture;
    else
        Texture->Clear();
    Texture->Width = uint16_t(width);
    Texture->Height = uint16_t(height);
    Texture->PhysicalWidth = uint16_t(width);
    Texture->PhysicalHeight = uint16_t(height);
    Texture->TexScale = 1.0f;
    Texture->Texture = Render_CreateTexture2D(
        width,
        height,
        TextureGPUFormat::TextureGPUFormat_RGBA4,
        pixels,
        TextureFormat::TextureFormat_Unsigned_RGBA8);

    assert(Texture->Texture != RENDER_TEXTUREHANDLE_INVALID);
    PhysicalWidth = width;
    PhysicalHeight = height;
    TexScale = 1.0f;
    CSprite::Init(width, height, pixels, skipHitMask);
}

void CTextSprite::Draw(int x, int y, bool checktrans)
{
    if (Texture)
        Texture->Draw(x, y, checktrans);
}

void CTextSprite::Draw_Tooltip(int x, int y, int width, int height)
{
    if (Texture)
        Texture->Draw_Tooltip(x, y, width, height);
}

uint16_t CHTMLText::WebLinkUnderMouse(int x, int y)
{
    x = g_MouseManager.Position.X - x;
    y = g_MouseManager.Position.Y - y;

    for (auto it = m_WebLinkRect.begin(); it != m_WebLinkRect.end(); ++it)
    {
        if (y >= (*it).StartY && y < (*it).StartY + (*it).EndY)
        {
            if (x >= (*it).StartX && x < (*it).StartX + (*it).EndX)
            {
                return it->LinkID;
            }
        }
    }

    return 0;
}
