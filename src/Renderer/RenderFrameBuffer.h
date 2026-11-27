// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#pragma once

#include "RenderTexture.h"
#include "../Point.h"

class CRenderFrameBuffer
{
private:
    bool m_Ready = false;
    frame_buffer_t m_FrameBuffer = {};
    uint32_t m_Width = 0;
    uint32_t m_Height = 0;
    TextureGPUFormat m_ColorFormat = TextureGPUFormat::TextureGPUFormat_RGBA8;
    bool m_HasDepthStencil = false;

public:
    CRenderFrameBuffer();
    ~CRenderFrameBuffer();

    bool Init(int width, int height);
    bool Init(const CSize &size) { return Init(size.Width, size.Height); }
#if defined(USE_GL3) || defined(USE_GLES)
    bool Init(int width, int height, TextureGPUFormat colorFormat, bool withDepthStencil = false);
    bool Init(const CSize &size, TextureGPUFormat colorFormat, bool withDepthStencil = false)
    {
        return Init(size.Width, size.Height, colorFormat, withDepthStencil);
    }
#endif
    void Free();
    void Release(bool generateMipmaps = false);
    bool Ready() const { return m_Ready; }
    bool Ready(int width, int height) const;
    bool Ready(const CSize &size) const { return Ready(size.Width, size.Height); }
    bool ReadyMinSize(int width, int height) const;
    bool ReadyMinSize(const CSize &size) const { return ReadyMinSize(size.Width, size.Height); }
    bool Use();
    void Draw(int x, int y);

    frame_buffer_t GetFrameBuffer() const { return m_FrameBuffer; }
    texture_handle_t GetTexture() const { return m_FrameBuffer.texture; }
    uint32_t GetWidth() const { return m_Width; }
    uint32_t GetHeight() const { return m_Height; }
    TextureGPUFormat GetColorFormat() const { return m_ColorFormat; }
    bool HasDepthStencil() const { return m_HasDepthStencil; }
    static int GetStackDepth();
};
