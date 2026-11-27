// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#include "RenderFrameBuffer.h"
#include "../GameWindow.h"
#include "RenderAPI.h"
#include "../Utility/PerfMarker.h"
#include "Renderer/RenderTypes.h"
#include <assert.h>

namespace {

struct FrameBufferStackEntry
{
    frame_buffer_t activeFb = {};
    frame_buffer_t prevFb = {};
    SetViewParamsCmd prevViewParams = {};
    SetViewParamsCmd activeViewParams = {};
};

constexpr int kMaxFrameBufferStackDepth = 16;
FrameBufferStackEntry s_fbStack[kMaxFrameBufferStackDepth];
int s_fbStackDepth = 0;

SetViewParamsCmd CaptureDefaultWindowViewParams()
{
    const auto windowSize = g_GameWindow.GetSize();
    const int w = windowSize.Width > 0 ? windowSize.Width : 1;
    const int h = windowSize.Height > 0 ? windowSize.Height : 1;
    return SetViewParamsCmd{ 0, 0, w, h, w, h, -150, 150, 1.f, false };
}

SetViewParamsCmd CaptureCurrentOuterViewParams()
{
    if (s_fbStackDepth > 0)
    {
        return s_fbStack[s_fbStackDepth - 1].activeViewParams;
    }

    if (g_renderCmdList != nullptr)
    {
        const auto &vp = g_renderCmdList->state.viewport;
        const int sceneWidth = vp.right - vp.left;
        const int sceneHeight = vp.sceneHeight;
        if (sceneWidth > 0 && sceneHeight > 0)
        {
            const auto windowSize = g_GameWindow.GetSize();
            const int windowWidth = windowSize.Width > 0 ? windowSize.Width : sceneWidth;
            const int windowHeight = vp.bottom + vp.top + sceneHeight;
            return SetViewParamsCmd{
                vp.left,
                vp.top,
                sceneWidth,
                sceneHeight,
                windowWidth,
                windowHeight > 0 ? windowHeight : sceneHeight,
                vp.nearZ,
                vp.farZ,
                vp.scale != 0.0f ? vp.scale : 1.f,
                vp.proj_flipped_y
            };
        }
    }

    return CaptureDefaultWindowViewParams();
}

} // namespace

CRenderFrameBuffer::CRenderFrameBuffer() = default;

CRenderFrameBuffer::~CRenderFrameBuffer()
{
    Free();
}

int CRenderFrameBuffer::GetStackDepth()
{
    return s_fbStackDepth;
}

bool CRenderFrameBuffer::Init(int width, int height)
{
#if defined(USE_GL3) || defined(USE_GLES)
    return Init(width, height, TextureGPUFormat::TextureGPUFormat_RGBA8, false);
#else
    ScopedPerfMarker(__FUNCTION__);
    Free();

    bool result = false;

    if (width > 0 && height > 0)
    {
        m_FrameBuffer = Render_CreateFrameBuffer(uint32_t(width), uint32_t(height));
        result = m_FrameBuffer.texture != RENDER_TEXTUREHANDLE_INVALID &&
                 m_FrameBuffer.handle != RENDER_FRAMEBUFFER_INVALID;
        m_Ready = result;
        if (result)
        {
            m_Width = uint32_t(width);
            m_Height = uint32_t(height);
            m_ColorFormat = TextureGPUFormat::TextureGPUFormat_RGBA8;
            m_HasDepthStencil = false;
        }
    }

    return result;
#endif
}

#if defined(USE_GL3) || defined(USE_GLES)
bool CRenderFrameBuffer::Init(
    int width, int height, TextureGPUFormat colorFormat, bool withDepthStencil)
{
    ScopedPerfMarker(__FUNCTION__);
    Free();

    bool result = false;

    if (width > 0 && height > 0)
    {
        m_FrameBuffer = Render_CreateFrameBuffer(
            uint32_t(width), uint32_t(height), colorFormat, withDepthStencil);
        result = m_FrameBuffer.texture != RENDER_TEXTUREHANDLE_INVALID &&
                 m_FrameBuffer.handle != RENDER_FRAMEBUFFER_INVALID;
        m_Ready = result;
        if (result)
        {
            m_Width = uint32_t(width);
            m_Height = uint32_t(height);
            m_ColorFormat = colorFormat;
            m_HasDepthStencil = withDepthStencil;
        }
    }

    return result;
}
#endif

void CRenderFrameBuffer::Free()
{
    ScopedPerfMarker(__FUNCTION__);

    if (m_FrameBuffer.handle != RENDER_FRAMEBUFFER_INVALID)
    {
        const framebuffer_handle_t targetHandle = m_FrameBuffer.handle;

        // If this FBO is currently at the top of the stack, pop and restore the
        // outer FBO + viewport before destroying it.
        while (s_fbStackDepth > 0 && s_fbStack[s_fbStackDepth - 1].activeFb.handle == targetHandle)
        {
            --s_fbStackDepth;
            const frame_buffer_t prevFb = s_fbStack[s_fbStackDepth].prevFb;
            const SetViewParamsCmd prevViewParams = s_fbStack[s_fbStackDepth].prevViewParams;
            if (g_renderCmdList != nullptr)
            {
                RenderAdd_SetFrameBuffer(g_renderCmdList, SetFrameBufferCmd{ prevFb });
                RenderAdd_SetViewParams(g_renderCmdList, prevViewParams);
            }
        }

        // If this FBO is buried deeper in the stack (an outer FBO freed while
        // an inner FBO is active), unlink it and forward its saved outer state
        // to the entry above it so inner Release() never binds a deleted FBO.
        int i = 0;
        while (i < s_fbStackDepth)
        {
            if (s_fbStack[i].activeFb.handle == targetHandle)
            {
                if (i + 1 < s_fbStackDepth)
                {
                    s_fbStack[i + 1].prevFb = s_fbStack[i].prevFb;
                    s_fbStack[i + 1].prevViewParams = s_fbStack[i].prevViewParams;
                }
                for (int j = i; j + 1 < s_fbStackDepth; ++j)
                {
                    s_fbStack[j] = s_fbStack[j + 1];
                }
                --s_fbStackDepth;
            }
            else
            {
                if (s_fbStack[i].prevFb.handle == targetHandle)
                {
                    s_fbStack[i].prevFb = frame_buffer_t{};
                    s_fbStack[i].prevViewParams = CaptureDefaultWindowViewParams();
                }
                ++i;
            }
        }

        Render_DestroyFrameBuffer(m_FrameBuffer);
    }

    m_FrameBuffer = {};
    m_Ready = false;
    m_Width = 0;
    m_Height = 0;
    m_HasDepthStencil = false;
}

void CRenderFrameBuffer::Release(bool generateMipmaps)
{
    ScopedPerfMarker(__FUNCTION__);

    frame_buffer_t prevFb = {};
    SetViewParamsCmd prevViewParams = CaptureDefaultWindowViewParams();

    if (s_fbStackDepth > 0)
    {
        --s_fbStackDepth;
        prevFb = s_fbStack[s_fbStackDepth].prevFb;
        prevViewParams = s_fbStack[s_fbStackDepth].prevViewParams;
    }
    else
    {
        Warning(Renderer, "CRenderFrameBuffer::Release called with empty FBO stack");
    }

    RenderAdd_SetFrameBuffer(g_renderCmdList, SetFrameBufferCmd{ prevFb });

    RenderAdd_SetTexture(
        g_renderCmdList,
        SetTextureCmd{ m_FrameBuffer.texture,
                       generateMipmaps ? TextureType::TextureType_Texture2D_Mipmapped
                                       : TextureType::TextureType_Texture2D });

    RenderAdd_SetViewParams(g_renderCmdList, prevViewParams);
}

bool CRenderFrameBuffer::Ready(int width, int height) const
{
    assert(width >= 0 && height >= 0);
    return (m_Ready && m_Width == uint32_t(width) && m_Height == uint32_t(height));
}

bool CRenderFrameBuffer::ReadyMinSize(int width, int height) const
{
    assert(width >= 0 && height >= 0);
    return (m_Ready && m_Width >= uint32_t(width) && m_Height >= uint32_t(height));
}

bool CRenderFrameBuffer::Use()
{
    ScopedPerfMarker(__FUNCTION__);
    bool result = false;

    if (m_Ready)
    {
        frame_buffer_t prevFb = {};
        HACKRender_GetFrameBuffer(g_renderCmdList, &prevFb);

        static constexpr bool flipped_y = true;
        const SetViewParamsCmd activeViewParams{ 0,
                                                 0,
                                                 int(m_Width),
                                                 int(m_Height),
                                                 int(m_Width),
                                                 int(m_Height),
                                                 -150,
                                                 150,
                                                 1.f,
                                                 flipped_y };

        assert(s_fbStackDepth < kMaxFrameBufferStackDepth);
        if (s_fbStackDepth >= kMaxFrameBufferStackDepth)
        {
            Error(Renderer, "CRenderFrameBuffer stack overflow (max=%d)", kMaxFrameBufferStackDepth);
            return false;
        }

        s_fbStack[s_fbStackDepth].activeFb = m_FrameBuffer;
        s_fbStack[s_fbStackDepth].prevFb = prevFb;
        s_fbStack[s_fbStackDepth].prevViewParams = CaptureCurrentOuterViewParams();
        s_fbStack[s_fbStackDepth].activeViewParams = activeViewParams;
        ++s_fbStackDepth;

        RenderAdd_SetFrameBuffer(g_renderCmdList, SetFrameBufferCmd{ m_FrameBuffer });
        RenderAdd_SetViewParams(g_renderCmdList, activeViewParams);

        result = true;
    }

    return result;
}

void CRenderFrameBuffer::Draw(int x, int y)
{
    ScopedPerfMarker(__FUNCTION__);
    SCOPED_GL_DEBUG_MARKER_LABEL("CRenderFrameBuffer::Draw");
    if (m_Ready)
    {
        auto cmd =
            DrawQuadCmd{ m_FrameBuffer.texture, x, y, m_Width, m_Height, 1.f, 1.f, g_ColorInvalid };
        RenderAdd_DrawQuad(g_renderCmdList, cmd);
    }
}
