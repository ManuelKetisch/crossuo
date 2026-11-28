// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#include <cstdlib>
#include <unordered_map>
#include <vector>
#include <xuocore/enumlist.h>
#include "RenderTexture.h"
#include "RenderAPI.h"
#if defined(XUO_SDL_GPU)
#include "GPU/RenderGPUDevice.h"
#endif
#include "../Utility/PerfMarker.h"
#include "common/logging/logging.h"

#if defined(USE_GL3) || defined(USE_GLES)
void RenderState_NotifyMaterial2DDestroyed(texture_handle_t tex);
#endif

namespace
{

struct StandaloneHDEntry
{
    CRenderTexture *tex = nullptr;
    uint64_t lastUsedFrame = 0;
    uint64_t lastUsedTick = 0;
};

struct StandaloneMaterialRecord
{
    texture_handle_t normalTex = RENDER_TEXTUREHANDLE_INVALID;
    texture_handle_t emissiveTex = RENDER_TEXTUREHANDLE_INVALID;
    uint8_t flags = RenderMaterial_None;
};

uint64_t s_standaloneFrameId = 1;
uint64_t s_standaloneLruClock = 0;
std::vector<StandaloneHDEntry> s_standaloneHDTextures;
std::unordered_map<texture_handle_t, StandaloneMaterialRecord> s_standaloneMaterials;
std::unordered_map<texture_handle_t, bool> s_arrayNormalIsDxt5nm;

void RegisterStandaloneMaterial(
    texture_handle_t albedoTex,
    texture_handle_t normalTex,
    texture_handle_t emissiveTex,
    uint8_t flags)
{
    if (albedoTex == RENDER_TEXTUREHANDLE_INVALID)
    {
        return;
    }
    if (normalTex == RENDER_TEXTUREHANDLE_INVALID && emissiveTex == RENDER_TEXTUREHANDLE_INVALID)
    {
        s_standaloneMaterials.erase(albedoTex);
        return;
    }
    StandaloneMaterialRecord rec;
    rec.normalTex = normalTex;
    rec.emissiveTex = emissiveTex;
    rec.flags = flags;
    s_standaloneMaterials[albedoTex] = rec;
}

void UnregisterStandaloneMaterial(texture_handle_t albedoTex)
{
    if (albedoTex != RENDER_TEXTUREHANDLE_INVALID && !s_standaloneMaterials.empty())
    {
        s_standaloneMaterials.erase(albedoTex);
    }
}

void PopulateQuadMaterial(const CRenderTexture *tex, bool hdPlaced, DrawQuadCmd &cmd)
{
    if (tex == nullptr)
    {
        return;
    }
    const uint8_t flags = tex->GetMaterialFlags();
    cmd.materialFlags = flags;
    if (hdPlaced)
    {
        cmd.normalTexture = tex->NormalArrayTexture;
        cmd.emissiveTexture = tex->EmissiveArrayTexture;
    }
    else
    {
        cmd.normalTexture = tex->NormalTexture;
        cmd.emissiveTexture = tex->EmissiveTexture;
    }
}

void RegisterStandaloneHD(CRenderTexture *tex)
{
    if (tex == nullptr)
    {
        return;
    }
    const int32_t idx = tex->StandaloneLruIndex;
    if (idx >= 0 && size_t(idx) < s_standaloneHDTextures.size() &&
        s_standaloneHDTextures[size_t(idx)].tex == tex)
    {
        s_standaloneHDTextures[size_t(idx)].lastUsedFrame = s_standaloneFrameId;
        s_standaloneHDTextures[size_t(idx)].lastUsedTick = ++s_standaloneLruClock;
        return;
    }
    StandaloneHDEntry entry;
    entry.tex = tex;
    entry.lastUsedFrame = s_standaloneFrameId;
    entry.lastUsedTick = ++s_standaloneLruClock;
    tex->StandaloneLruIndex = int32_t(s_standaloneHDTextures.size());
    s_standaloneHDTextures.push_back(entry);
}

void UnregisterStandaloneHD(CRenderTexture *tex)
{
    if (tex == nullptr)
    {
        return;
    }
    const int32_t idx = tex->StandaloneLruIndex;
    if (idx < 0 || size_t(idx) >= s_standaloneHDTextures.size() ||
        s_standaloneHDTextures[size_t(idx)].tex != tex)
    {
        tex->StandaloneLruIndex = -1;
        return;
    }
    const size_t uIdx = size_t(idx);
    const size_t lastIdx = s_standaloneHDTextures.size() - 1u;
    if (uIdx != lastIdx)
    {
        s_standaloneHDTextures[uIdx] = s_standaloneHDTextures[lastIdx];
        if (s_standaloneHDTextures[uIdx].tex != nullptr)
        {
            s_standaloneHDTextures[uIdx].tex->StandaloneLruIndex = idx;
        }
    }
    s_standaloneHDTextures.pop_back();
    tex->StandaloneLruIndex = -1;
}

void TouchStandaloneHD(CRenderTexture *tex)
{
    if (tex == nullptr)
    {
        return;
    }
    const int32_t idx = tex->StandaloneLruIndex;
    if (idx >= 0 && size_t(idx) < s_standaloneHDTextures.size() &&
        s_standaloneHDTextures[size_t(idx)].tex == tex)
    {
        s_standaloneHDTextures[size_t(idx)].lastUsedFrame = s_standaloneFrameId;
        s_standaloneHDTextures[size_t(idx)].lastUsedTick = ++s_standaloneLruClock;
    }
}

// Clamps standalone compressed mipCount to 1 if 4x4 block-padded mip dimensions diverge
// from standard GL mip halving (max(1, prev >> 1)), preventing incomplete mip chains
// (e.g. 10x10 -> padded 12x12 mip0, padded 8x8 != 6x6 mip1).
uint32_t ComputeSafeStandaloneCompressedMipCount(
    const HDMipLevelUpload *mips, uint32_t mipCount)
{
    if (mips == nullptr || mipCount == 0u || mips[0].data == nullptr || mips[0].dataSize == 0u)
    {
        return 0u;
    }
    uint32_t prevW = (mips[0].paddedWidth > 0u) ? mips[0].paddedWidth : HDArray_AlignBlock4(mips[0].width);
    uint32_t prevH = (mips[0].paddedHeight > 0u) ? mips[0].paddedHeight : HDArray_AlignBlock4(mips[0].height);
    for (uint32_t m = 1u; m < mipCount; ++m)
    {
        if (mips[m].data == nullptr || mips[m].dataSize == 0u)
        {
            return 1u;
        }
        const uint32_t mw =
            (mips[m].paddedWidth > 0u) ? mips[m].paddedWidth : HDArray_AlignBlock4(mips[m].width);
        const uint32_t mh =
            (mips[m].paddedHeight > 0u) ? mips[m].paddedHeight : HDArray_AlignBlock4(mips[m].height);
        const uint32_t expectW = (prevW > 1u) ? (prevW >> 1u) : 1u;
        const uint32_t expectH = (prevH > 1u) ? (prevH >> 1u) : 1u;
        if (mw != expectW || mh != expectH)
        {
            return 1u;
        }
        prevW = mw;
        prevH = mh;
    }
    return mipCount;
}

} // namespace

CRenderTexture::~CRenderTexture()
{
    Clear();
}

void CRenderTexture::Draw(int x, int y, bool checktrans)
{
    ScopedPerfMarker(__FUNCTION__);
    const bool hdPlaced = IsHDArrayPlaced();
    if (Texture == RENDER_TEXTUREHANDLE_INVALID && !hdPlaced)
        return;

    DrawQuadCmd cmd{};
    if (hdPlaced)
    {
        TouchArraySlot();
        cmd = DrawQuadCmd{ ArrayTexture, x, y, Width, Height, ArtU, ArtV };
        cmd.layer = float(ArrayLayer);
    }
    else
    {
        if (TrackedStandaloneVramBytes > 0)
        {
            TouchStandaloneSlot();
        }
        cmd = DrawQuadCmd{ Texture, x, y, Width, Height, StandaloneU, StandaloneV };
    }
    PopulateQuadMaterial(this, hdPlaced, cmd);
    static const bool trace = getenv("XUO_GL1_TRACE") != nullptr;
    if (trace)
    {
        Warning(Renderer, "TEXDRAW tex=%u at=(%d,%d) size=(%ux%u) checktrans=%d", cmd.texture, x, y,
                 Width, Height, (int)checktrans);
    }
    if (checktrans)
    {
        SCOPED_GL_DEBUG_MARKER_LABEL("Object with Transparency");
        // single draw: blending is enabled and the shader forces alpha to
        // 1.0 outside the circle of transparency (previously a blended pass
        // plus a stencil-tested opaque pass)
        const int baseMode = Render_GetCurrentDrawMode();
        RenderAdd_SetDrawMode(
            g_renderCmdList, SetDrawModeCmd{ baseMode + SDM_CHECKTRANS_BASE });
        RenderAdd_SetBlend(
            g_renderCmdList,
            BlendStateCmd{ BlendFactor::BlendFactor_SrcAlpha,
                           BlendFactor::BlendFactor_OneMinusSrcAlpha });
        RenderAdd_DrawQuad(g_renderCmdList, cmd);
        RenderAdd_SetDrawMode(g_renderCmdList, SetDrawModeCmd{ baseMode });
        RenderAdd_DisableBlend(g_renderCmdList);
    }
    else
    {
        RenderAdd_DrawQuad(g_renderCmdList, cmd);
    }
}

void CRenderTexture::Draw(int x, int y, int width, int height, bool checktrans)
{
    ScopedPerfMarker(__FUNCTION__);
    const bool hdPlaced = IsHDArrayPlaced();
    if ((Texture == RENDER_TEXTUREHANDLE_INVALID && !hdPlaced) || Width == 0 || Height == 0)
    {
        return;
    }

    if (width == 0)
    {
        width = Width;
    }

    if (height == 0)
    {
        height = Height;
    }
    if (width <= 0 || height <= 0)
    {
        return;
    }

    if (hdPlaced)
    {
        TouchArraySlot();
    }
    else if (TrackedStandaloneVramBytes > 0)
    {
        TouchStandaloneSlot();
    }

#if defined(XUO_SDL_GPU)
    const bool isGpuBackend = Render_IsGPUBackend();
#else
    const bool isGpuBackend = false;
#endif
    // OpenGL standalone HD textures (RGBA8 / compressed) are configured with GL_CLAMP_TO_EDGE
    // to prevent edge bleed on linear sprites, so tile them via sub-quads just like padded textures.
    const bool tileSubQuads = hdPlaced || (StandaloneU < 1.0f || StandaloneV < 1.0f) ||
                              (TrackedStandaloneVramBytes > 0 && !isGpuBackend);
    const texture_handle_t drawTex = hdPlaced ? ArrayTexture : Texture;
    const float maxU = hdPlaced ? ArtU : StandaloneU;
    const float maxV = hdPlaced ? ArtV : StandaloneV;
    const float drawLayer = hdPlaced ? float(ArrayLayer) : -1.0f;

    auto emitQuad = [&]() {
        if (tileSubQuads && (width > int(Width) || height > int(Height)))
        {
            // Tiled draw on a padded array layer or compressed 2D fallback:
            // emit sub-quads capped to [0..maxU] x [0..maxV] so UVs never bleed into padding.
            for (int ty = 0; ty < height; ty += int(Height))
            {
                const int stepH = ((height - ty) < int(Height)) ? (height - ty) : int(Height);
                const float vFrac = (float(stepH) / float(Height)) * maxV;
                for (int tx = 0; tx < width; tx += int(Width))
                {
                    const int stepW = ((width - tx) < int(Width)) ? (width - tx) : int(Width);
                    const float uFrac = (float(stepW) / float(Width)) * maxU;
                    DrawQuadCmd tileCmd{
                        drawTex, x + tx, y + ty, uint32_t(stepW), uint32_t(stepH), uFrac, vFrac
                    };
                    tileCmd.layer = drawLayer;
                    PopulateQuadMaterial(this, hdPlaced, tileCmd);
                    RenderAdd_DrawQuad(g_renderCmdList, tileCmd);
                }
            }
        }
        else
        {
            DrawQuadCmd cmd{ drawTex,
                             x,
                             y,
                             uint32_t(width),
                             uint32_t(height),
                             (float(width) / float(Width)) * maxU,
                             (float(height) / float(Height)) * maxV };
            cmd.layer = drawLayer;
            PopulateQuadMaterial(this, hdPlaced, cmd);
            RenderAdd_DrawQuad(g_renderCmdList, cmd);
        }
    };

    if (checktrans)
    {
        SCOPED_GL_DEBUG_MARKER_LABEL("Object With Transparency 2");
        // single draw: blending is enabled and the shader forces alpha to
        // 1.0 outside the circle of transparency (previously a blended pass
        // plus a stencil-tested opaque pass)
        const int baseMode = Render_GetCurrentDrawMode();
        RenderAdd_SetDrawMode(
            g_renderCmdList, SetDrawModeCmd{ baseMode + SDM_CHECKTRANS_BASE });
        RenderAdd_SetBlend(
            g_renderCmdList,
            BlendStateCmd{ BlendFactor::BlendFactor_SrcAlpha,
                           BlendFactor::BlendFactor_OneMinusSrcAlpha });
        emitQuad();
        RenderAdd_SetDrawMode(g_renderCmdList, SetDrawModeCmd{ baseMode });
        RenderAdd_DisableBlend(g_renderCmdList);
    }
    else
    {
        emitQuad();
    }
}

void CRenderTexture::Draw_Tooltip(int x, int y, int width, int height)
{
    SCOPED_GL_DEBUG_MARKER_LABEL("CRenderTexture::Draw_Tooltip");
    RenderAdd_SetBlend(
        g_renderCmdList,
        BlendStateCmd{ BlendFactor::BlendFactor_SrcAlpha,
        BlendFactor::BlendFactor_OneMinusSrcAlpha });
    RenderAdd_DrawUntexturedQuad(
        g_renderCmdList,
        DrawUntexturedQuadCmd{ x, y, uint32_t(width), uint32_t(height), { 0.f, 0.f, 0.f, 0.5f } });
    RenderAdd_DisableBlend(g_renderCmdList);

    const bool hdPlaced = IsHDArrayPlaced();
    if (Texture == RENDER_TEXTUREHANDLE_INVALID && !hdPlaced)
    {
        return;
    }
    DrawQuadCmd cmd{};
    if (hdPlaced)
    {
        TouchArraySlot();
        cmd = DrawQuadCmd{ ArrayTexture, x + 6, y + 4, Width, Height, ArtU, ArtV };
        cmd.layer = float(ArrayLayer);
    }
    else
    {
        if (TrackedStandaloneVramBytes > 0)
        {
            TouchStandaloneSlot();
        }
        cmd = DrawQuadCmd{ Texture, x + 6, y + 4, Width, Height, StandaloneU, StandaloneV };
    }
    RenderAdd_DrawQuad(g_renderCmdList, cmd);
}

void CRenderTexture::DrawRotated(int x, int y, float angle)
{
    // DrawRotatedQuadCmd supports standalone 2D textures only (no array layer field).
    if (Texture == RENDER_TEXTUREHANDLE_INVALID)
    {
        return;
    }
    if (TrackedStandaloneVramBytes > 0)
    {
        TouchStandaloneSlot();
    }

    auto cmd = DrawRotatedQuadCmd{
        Texture, x, y - Height, Width, Height, angle, StandaloneU, StandaloneV
    };
    RenderAdd_DrawRotatedQuad(g_renderCmdList, cmd);
}

void CRenderTexture::DrawTransparent(int x, int y, bool stencil)
{
    const bool hdPlaced = IsHDArrayPlaced();
    if (Texture == RENDER_TEXTUREHANDLE_INVALID && !hdPlaced)
    {
        return;
    }

    DrawQuadCmd cmd{};
    if (hdPlaced)
    {
        TouchArraySlot();
        cmd = DrawQuadCmd{ ArrayTexture, x, y, Width, Height, ArtU, ArtV, { 1.f, 1.f, 1.f, 0.25f } };
        cmd.layer = float(ArrayLayer);
    }
    else
    {
        if (TrackedStandaloneVramBytes > 0)
        {
            TouchStandaloneSlot();
        }
        cmd = DrawQuadCmd{
            Texture, x, y, Width, Height, StandaloneU, StandaloneV, { 1.f, 1.f, 1.f, 0.25f }
        };
    }
    PopulateQuadMaterial(this, hdPlaced, cmd);
    RenderAdd_SetBlend(
        g_renderCmdList,
        BlendStateCmd{ BlendFactor::BlendFactor_SrcAlpha,
                       BlendFactor::BlendFactor_OneMinusSrcAlpha });

    if (stencil)
    {
        // single draw: blending stays enabled and the shader forces alpha to
        // 1.0 outside the circle of transparency (previously a blended pass at
        // 0.25 alpha plus a stencil-tested pass at full opacity)
        const int baseMode = Render_GetCurrentDrawMode();
        RenderAdd_SetDrawMode(
            g_renderCmdList, SetDrawModeCmd{ baseMode + SDM_CHECKTRANS_BASE });
        RenderAdd_DrawQuad(g_renderCmdList, cmd);
        RenderAdd_SetDrawMode(g_renderCmdList, SetDrawModeCmd{ baseMode });
    }
    else
    {
        RenderAdd_DrawQuad(g_renderCmdList, cmd);
    }

    RenderAdd_DisableBlend(g_renderCmdList);
}

void CRenderTexture::InvalidateHDArraySlot()
{
    ArrayLayer = -1;
    ArrayTier = HDArrayTier_Invalid;
    ArrayGeneration = 0;
    ArrayTexture = RENDER_TEXTUREHANDLE_INVALID;
    NormalArrayTexture = RENDER_TEXTUREHANDLE_INVALID;
    EmissiveArrayTexture = RENDER_TEXTUREHANDLE_INVALID;
    if (NormalTexture == RENDER_TEXTUREHANDLE_INVALID)
    {
        HasNormalData = false;
        NormalIsDxt5nm = false;
    }
    if (EmissiveTexture == RENDER_TEXTUREHANDLE_INVALID)
    {
        HasEmissiveData = false;
    }
    ArtU = 1.0f;
    ArtV = 1.0f;
}

uint8_t CRenderTexture::GetMaterialFlags() const
{
    const bool hasN = HasNormalMap();
    const bool hasE = HasEmissiveMap();
    if (!hasN && !hasE)
    {
        return RenderMaterial_Explicit;
    }
    uint8_t flags = RenderMaterial_Explicit;
    if (hasN)
    {
        flags |= RenderMaterial_HasNormal;
        if (NormalIsDxt5nm)
        {
            flags |= RenderMaterial_NormalDXT5nm;
        }
    }
    if (hasE)
    {
        flags |= RenderMaterial_HasEmissive;
    }
    return flags;
}

bool CRenderTexture::LookupStandaloneMaterial(
    texture_handle_t albedoTex,
    texture_handle_t &outNormalTex,
    texture_handle_t &outEmissiveTex,
    uint8_t &outFlags)
{
    outNormalTex = RENDER_TEXTUREHANDLE_INVALID;
    outEmissiveTex = RENDER_TEXTUREHANDLE_INVALID;
    outFlags = RenderMaterial_None;
    if (albedoTex == RENDER_TEXTUREHANDLE_INVALID || s_standaloneMaterials.empty())
    {
        return false;
    }
    auto it = s_standaloneMaterials.find(albedoTex);
    if (it == s_standaloneMaterials.end())
    {
        return false;
    }
    outNormalTex = it->second.normalTex;
    outEmissiveTex = it->second.emissiveTex;
    outFlags = it->second.flags;
    return true;
}

bool CRenderTexture::IsArrayNormalDxt5nm(texture_handle_t albedoArray)
{
    if (albedoArray == RENDER_TEXTUREHANDLE_INVALID || s_arrayNormalIsDxt5nm.empty())
    {
        return false;
    }
    auto it = s_arrayNormalIsDxt5nm.find(albedoArray);
    return (it != s_arrayNormalIsDxt5nm.end()) ? it->second : false;
}

bool CRenderTexture::HasAnyDxt5nmArray()
{
    for (const auto &kv : s_arrayNormalIsDxt5nm)
    {
        if (kv.second)
        {
            return true;
        }
    }
    return false;
}

texture_handle_t CRenderTexture::GetArrayTexture() const
{
    if (ArrayTexture != RENDER_TEXTUREHANDLE_INVALID)
    {
        return ArrayTexture;
    }
#if defined(USE_GL3) || defined(USE_GLES)
    if (ArrayLayer >= 0 && ArrayTier < 0)
    {
        return Render_ArtArrayTexture();
    }
#endif
    return RENDER_TEXTUREHANDLE_INVALID;
}

texture_handle_t CRenderTexture::GetNormalTexture() const
{
    if (IsHDArrayPlaced() && NormalArrayTexture != RENDER_TEXTUREHANDLE_INVALID)
    {
        return NormalArrayTexture;
    }
    return NormalTexture;
}

texture_handle_t CRenderTexture::GetEmissiveTexture() const
{
    if (IsHDArrayPlaced() && EmissiveArrayTexture != RENDER_TEXTUREHANDLE_INVALID)
    {
        return EmissiveArrayTexture;
    }
    return EmissiveTexture;
}

void CRenderTexture::TouchArraySlot()
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (ArrayTier >= 0 && ArrayLayer >= 0)
    {
        Render_HDArrayTouch(ArrayTier, ArrayLayer, this, ArrayGeneration);
    }
#endif
}

void CRenderTexture::TouchStandaloneSlot()
{
    if (TrackedStandaloneVramBytes > 0)
    {
        TouchStandaloneHD(this);
    }
}

void CRenderTexture::BeginFrame()
{
    ++s_standaloneFrameId;
}

uint64_t CRenderTexture::EvictStandaloneHDTextures(uint64_t bytesNeeded)
{
    uint64_t freed = 0ULL;
#if defined(USE_GL3) || defined(USE_GLES)
    while (freed < bytesNeeded && !s_standaloneHDTextures.empty())
    {
        int victimIdx = -1;
        uint64_t oldestTick = ~0ULL;
        for (size_t i = 0; i < s_standaloneHDTextures.size(); ++i)
        {
            const StandaloneHDEntry &ent = s_standaloneHDTextures[i];
            if (ent.tex == nullptr)
            {
                victimIdx = int(i);
                break;
            }
            // Same-frame eviction pin (ADR-003 §3.2): NEVER destroy textures already
            // queued/drawn in the current frame!
            if (ent.lastUsedFrame >= s_standaloneFrameId)
            {
                continue;
            }
            if (victimIdx < 0 || ent.lastUsedTick < oldestTick)
            {
                oldestTick = ent.lastUsedTick;
                victimIdx = int(i);
            }
        }
        if (victimIdx < 0)
        {
            // All standalone HD textures are pinned to the current frame; stop cleanly.
            break;
        }
        CRenderTexture *victim = s_standaloneHDTextures[size_t(victimIdx)].tex;
        if (victim == nullptr)
        {
            const size_t uIdx = size_t(victimIdx);
            const size_t lastIdx = s_standaloneHDTextures.size() - 1u;
            if (uIdx != lastIdx)
            {
                s_standaloneHDTextures[uIdx] = s_standaloneHDTextures[lastIdx];
                if (s_standaloneHDTextures[uIdx].tex != nullptr)
                {
                    s_standaloneHDTextures[uIdx].tex->StandaloneLruIndex = victimIdx;
                }
            }
            s_standaloneHDTextures.pop_back();
            continue;
        }
        const uint64_t victimBytes = victim->TrackedStandaloneVramBytes;
        // Release GPU handles & unregister from standalone LRU while keeping logical dims intact.
        UnregisterStandaloneHD(victim);
        UnregisterStandaloneMaterial(victim->Texture);
        if (victim->TrackedStandaloneVramBytes > 0)
        {
            Render_HDTrackStandaloneVram(-int64_t(victim->TrackedStandaloneVramBytes));
            victim->TrackedStandaloneVramBytes = 0;
        }
        if (victim->Texture != RENDER_TEXTUREHANDLE_INVALID)
        {
            Render_DestroyTexture(victim->Texture);
            victim->Texture = RENDER_TEXTUREHANDLE_INVALID;
        }
        if (victim->NormalTexture != RENDER_TEXTUREHANDLE_INVALID)
        {
            RenderState_NotifyMaterial2DDestroyed(victim->NormalTexture);
            Render_DestroyTexture(victim->NormalTexture);
            victim->NormalTexture = RENDER_TEXTUREHANDLE_INVALID;
        }
        if (victim->EmissiveTexture != RENDER_TEXTUREHANDLE_INVALID)
        {
            RenderState_NotifyMaterial2DDestroyed(victim->EmissiveTexture);
            Render_DestroyTexture(victim->EmissiveTexture);
            victim->EmissiveTexture = RENDER_TEXTUREHANDLE_INVALID;
        }
        victim->HasNormalData = false;
        victim->HasEmissiveData = false;
        victim->NormalIsDxt5nm = false;
        freed += victimBytes;
    }
#else
    (void)bytesNeeded;
#endif
    return freed;
}

void CRenderTexture::Clear()
{
    UnregisterStandaloneHD(this);
    UnregisterStandaloneMaterial(Texture);
    // the array placement is a property of the texture object: once the
    // texture handle is gone the sprite must be re-placed (the array layer
    // still holds the previous pixels, and the stale layer index would keep
    // a recycled name sampling it)
#if defined(USE_GL3) || defined(USE_GLES)
    if (ArrayTier >= 0 && ArrayLayer >= 0)
    {
        // Unregister from tiered HD LRU bucket BEFORE destroying this owner
        // so owner back-pointers NEVER dangle (ADR-003 §3.2).
        Render_HDArrayRelease(ArrayTier, ArrayLayer, this, ArrayGeneration);
    }
    else if (ArrayLayer >= 0)
    {
        // hand the layer back so the next placement reuses it instead of
        // growing the array (release before resetting the cache)
        Render_ArtArrayRelease(ArrayLayer);
    }
    if (TrackedStandaloneVramBytes > 0)
    {
        Render_HDTrackStandaloneVram(-int64_t(TrackedStandaloneVramBytes));
        TrackedStandaloneVramBytes = 0;
    }
#endif
    InvalidateHDArraySlot();
    Width = 0;
    Height = 0;
    PhysicalWidth = 0;
    PhysicalHeight = 0;
    TexScale = 1.0f;
    StandaloneU = 1.0f;
    StandaloneV = 1.0f;
    if (Texture != RENDER_TEXTUREHANDLE_INVALID)
    {
        Render_DestroyTexture(Texture);
        Texture = RENDER_TEXTUREHANDLE_INVALID;
    }
    if (NormalTexture != RENDER_TEXTUREHANDLE_INVALID)
    {
#if defined(USE_GL3) || defined(USE_GLES)
        RenderState_NotifyMaterial2DDestroyed(NormalTexture);
#endif
        Render_DestroyTexture(NormalTexture);
        NormalTexture = RENDER_TEXTUREHANDLE_INVALID;
    }
    if (EmissiveTexture != RENDER_TEXTUREHANDLE_INVALID)
    {
#if defined(USE_GL3) || defined(USE_GLES)
        RenderState_NotifyMaterial2DDestroyed(EmissiveTexture);
#endif
        Render_DestroyTexture(EmissiveTexture);
        EmissiveTexture = RENDER_TEXTUREHANDLE_INVALID;
    }
    HasNormalData = false;
    HasEmissiveData = false;
    NormalIsDxt5nm = false;
}

bool CRenderTexture::Init(
    uint32_t width,
    uint32_t height,
    TextureGPUFormat gpuFormat,
    void *pixels,
    TextureFormat pixelsFormat)
{
    Clear();
    if (width == 0 || height == 0 || width > 0xffff || height > 0xffff)
    {
        return false;
    }

    const texture_handle_t tex =
        Render_CreateTexture2D(width, height, gpuFormat, pixels, pixelsFormat);
    if (tex == RENDER_TEXTUREHANDLE_INVALID)
    {
        return false;
    }

    Width = uint16_t(width);
    Height = uint16_t(height);
    PhysicalWidth = uint16_t(width);
    PhysicalHeight = uint16_t(height);
    TexScale = 1.0f;
    Texture = tex;
    return true;
}

bool CRenderTexture::UploadHD(const HDArrayUploadDesc &desc, bool tryTieredArray)
{
    Clear();
    if (desc.logicalWidth == 0 || desc.logicalHeight == 0 || desc.physicalWidth == 0 ||
        desc.physicalHeight == 0 || desc.logicalWidth > 0xffff || desc.logicalHeight > 0xffff ||
        desc.physicalWidth > 0xffff || desc.physicalHeight > 0xffff ||
        desc.mipCount == 0 || desc.albedoMips == nullptr || desc.albedoMips[0].data == nullptr)
    {
        return false;
    }

    Width = uint16_t(desc.logicalWidth);
    Height = uint16_t(desc.logicalHeight);
    PhysicalWidth = uint16_t(desc.physicalWidth);
    PhysicalHeight = uint16_t(desc.physicalHeight);
    TexScale = (desc.texScale >= 1.0f) ? desc.texScale : 1.0f;

#if defined(USE_GL3) || defined(USE_GLES)
    const bool hasNormalInput = (desc.normalMips != nullptr && desc.normalMips[0].data != nullptr);
    const bool hasEmissiveInput =
        (desc.emissiveMips != nullptr && desc.emissiveMips[0].data != nullptr);
    const bool normalIsDxt5nm = IsDxt5nmNormalFormat(desc.compressed, desc.internalFormatNormal);

    if (tryTieredArray)
    {
        const HDArrayPlacement place = Render_HDArrayUpload(this, desc);
        if (!place.usedStandaloneFallback && place.layer >= 0 && place.tier >= 0 &&
            place.albedoArray != RENDER_TEXTUREHANDLE_INVALID)
        {
            ArrayTier = place.tier;
            ArrayLayer = place.layer;
            ArrayGeneration = place.generation;
            ArrayTexture = place.albedoArray;
            NormalArrayTexture = place.normalArray;
            EmissiveArrayTexture = place.emissiveArray;
            HasNormalData = hasNormalInput && (place.normalArray != RENDER_TEXTUREHANDLE_INVALID);
            HasEmissiveData =
                hasEmissiveInput && (place.emissiveArray != RENDER_TEXTUREHANDLE_INVALID);
            NormalIsDxt5nm = HasNormalData && normalIsDxt5nm;
            s_arrayNormalIsDxt5nm[place.albedoArray] = normalIsDxt5nm;
            ArtU = place.artU;
            ArtV = place.artV;
            return true;
        }
    }

    // Standalone 2D fallback (>512px sprites, single-frame LRU pin overflow, or explicit 2D)
    // Pre-check active hard VRAM cap BEFORE allocating standalone 2D GPU textures (ADR-003 §3.6 #3).
    uint64_t neededStandaloneBytes = 0;
    if (desc.compressed)
    {
        auto sumCompressedMips = [&](const HDMipLevelUpload *mips) {
            if (mips == nullptr)
            {
                return;
            }
            for (uint32_t m = 0; m < desc.mipCount; ++m)
            {
                if (mips[m].data == nullptr || mips[m].dataSize == 0u)
                {
                    break;
                }
                neededStandaloneBytes += mips[m].dataSize;
            }
        };
        sumCompressedMips(desc.albedoMips);
        sumCompressedMips(desc.normalMips);
        sumCompressedMips(desc.emissiveMips);
    }
    else
    {
        const uint64_t mapBytes =
            uint64_t(desc.physicalWidth) * uint64_t(desc.physicalHeight) * 4ULL;
        neededStandaloneBytes = mapBytes;
        if (desc.normalMips != nullptr && desc.normalMips[0].data != nullptr)
        {
            neededStandaloneBytes += mapBytes;
        }
        if (desc.emissiveMips != nullptr && desc.emissiveMips[0].data != nullptr)
        {
            neededStandaloneBytes += mapBytes;
        }
    }

    auto resetOnFail = [this]() {
        Clear();
        return false;
    };

    if (!Render_HDArrayCanAllocateVram(neededStandaloneBytes))
    {
        // Hard <= 1.5 GB (or Tier B) LRU VRAM cap enforcement: evict oldest standalone
        // 2D HD overflow textures first before rejecting the upload (ADR-003 §3.6 #3).
        EvictStandaloneHDTextures(neededStandaloneBytes);
    }
    if (!Render_HDArrayCanAllocateVram(neededStandaloneBytes))
    {
        Warning(
            Renderer,
            "HD standalone 2D upload (%ux%u, %llu B) rejected: would exceed hard VRAM cap",
            (unsigned int)desc.physicalWidth,
            (unsigned int)desc.physicalHeight,
            (unsigned long long)neededStandaloneBytes);
        return resetOnFail();
    }

    uint64_t standaloneBytes = 0;
    if (desc.compressed)
    {
        const uint32_t safeAlbedoMips =
            ComputeSafeStandaloneCompressedMipCount(desc.albedoMips, desc.mipCount);
        Texture = Render_CreateTexture2DCompressed(
            desc.physicalWidth,
            desc.physicalHeight,
            desc.internalFormatAlbedo,
            desc.albedoMips,
            safeAlbedoMips);
        if (Texture == RENDER_TEXTUREHANDLE_INVALID)
        {
            return resetOnFail();
        }
        for (uint32_t m = 0; m < safeAlbedoMips; ++m)
        {
            standaloneBytes += desc.albedoMips[m].dataSize;
        }
        if (desc.normalMips != nullptr && desc.normalMips[0].data != nullptr)
        {
            const uint32_t safeNormalMips =
                ComputeSafeStandaloneCompressedMipCount(desc.normalMips, desc.mipCount);
            NormalTexture = Render_CreateTexture2DCompressed(
                desc.physicalWidth,
                desc.physicalHeight,
                desc.internalFormatNormal,
                desc.normalMips,
                safeNormalMips);
            if (NormalTexture != RENDER_TEXTUREHANDLE_INVALID)
            {
                for (uint32_t m = 0; m < safeNormalMips; ++m)
                {
                    standaloneBytes += desc.normalMips[m].dataSize;
                }
            }
        }
        if (desc.emissiveMips != nullptr && desc.emissiveMips[0].data != nullptr)
        {
            const uint32_t safeEmissiveMips =
                ComputeSafeStandaloneCompressedMipCount(desc.emissiveMips, desc.mipCount);
            EmissiveTexture = Render_CreateTexture2DCompressed(
                desc.physicalWidth,
                desc.physicalHeight,
                desc.internalFormatEmissive,
                desc.emissiveMips,
                safeEmissiveMips);
            if (EmissiveTexture != RENDER_TEXTUREHANDLE_INVALID)
            {
                for (uint32_t m = 0; m < safeEmissiveMips; ++m)
                {
                    standaloneBytes += desc.emissiveMips[m].dataSize;
                }
            }
        }
        const HDArrayBlockPadding pad =
            HDArray_ComputeBlockPadding(desc.physicalWidth, desc.physicalHeight, 0u);
        StandaloneU = pad.uScalePadded;
        StandaloneV = pad.vScalePadded;
        ArtU = 1.0f;
        ArtV = 1.0f;
    }
    else
    {
        Texture = Render_CreateTexture2DRGBA8(
            desc.physicalWidth, desc.physicalHeight, desc.albedoMips[0].data);
        if (Texture == RENDER_TEXTUREHANDLE_INVALID)
        {
            return resetOnFail();
        }
        const uint64_t mapBytes =
            uint64_t(desc.physicalWidth) * uint64_t(desc.physicalHeight) * 4ULL;
        standaloneBytes += mapBytes;
        if (desc.normalMips != nullptr && desc.normalMips[0].data != nullptr)
        {
            NormalTexture = Render_CreateTexture2DRGBA8(
                desc.physicalWidth, desc.physicalHeight, desc.normalMips[0].data);
            if (NormalTexture != RENDER_TEXTUREHANDLE_INVALID)
            {
                standaloneBytes += mapBytes;
            }
        }
        if (desc.emissiveMips != nullptr && desc.emissiveMips[0].data != nullptr)
        {
            EmissiveTexture = Render_CreateTexture2DRGBA8(
                desc.physicalWidth, desc.physicalHeight, desc.emissiveMips[0].data);
            if (EmissiveTexture != RENDER_TEXTUREHANDLE_INVALID)
            {
                standaloneBytes += mapBytes;
            }
        }
        StandaloneU = 1.0f;
        StandaloneV = 1.0f;
        ArtU = 1.0f;
        ArtV = 1.0f;
    }

    HasNormalData = (NormalTexture != RENDER_TEXTUREHANDLE_INVALID);
    HasEmissiveData = (EmissiveTexture != RENDER_TEXTUREHANDLE_INVALID);
    NormalIsDxt5nm = HasNormalData && normalIsDxt5nm;

    TrackedStandaloneVramBytes = standaloneBytes;
    Render_HDTrackStandaloneVram(int64_t(standaloneBytes));
    RegisterStandaloneHD(this);
    if (HasNormalData || HasEmissiveData)
    {
        RegisterStandaloneMaterial(Texture, NormalTexture, EmissiveTexture, GetMaterialFlags());
    }
    return true;
#else
    (void)tryTieredArray;
    return false;
#endif
}

bool CRenderTexture::UploadHDUncompressed(
    int logicalW,
    int logicalH,
    int physicalW,
    int physicalH,
    float texScale,
    const uint32_t *albedoRgba,
    const uint32_t *normalRgba,
    const uint32_t *emissiveRgba,
    bool tryTieredArray)
{
    if (logicalW <= 0 || logicalH <= 0 || physicalW <= 0 || physicalH <= 0 || albedoRgba == nullptr)
    {
        return false;
    }

    HDMipLevelUpload albedoMip = {};
    albedoMip.width = uint32_t(physicalW);
    albedoMip.height = uint32_t(physicalH);
    albedoMip.paddedWidth = uint32_t(physicalW);
    albedoMip.paddedHeight = uint32_t(physicalH);
    albedoMip.data = albedoRgba;
    albedoMip.dataSize = uint32_t(physicalW) * uint32_t(physicalH) * 4u;

    HDMipLevelUpload normalMip = {};
    if (normalRgba != nullptr)
    {
        normalMip.width = uint32_t(physicalW);
        normalMip.height = uint32_t(physicalH);
        normalMip.paddedWidth = uint32_t(physicalW);
        normalMip.paddedHeight = uint32_t(physicalH);
        normalMip.data = normalRgba;
        normalMip.dataSize = albedoMip.dataSize;
    }

    HDMipLevelUpload emissiveMip = {};
    if (emissiveRgba != nullptr)
    {
        emissiveMip.width = uint32_t(physicalW);
        emissiveMip.height = uint32_t(physicalH);
        emissiveMip.paddedWidth = uint32_t(physicalW);
        emissiveMip.paddedHeight = uint32_t(physicalH);
        emissiveMip.data = emissiveRgba;
        emissiveMip.dataSize = albedoMip.dataSize;
    }

    HDArrayUploadDesc desc = {};
    desc.logicalWidth = uint32_t(logicalW);
    desc.logicalHeight = uint32_t(logicalH);
    desc.physicalWidth = uint32_t(physicalW);
    desc.physicalHeight = uint32_t(physicalH);
    desc.texScale = texScale;
    desc.compressed = false;
    desc.mipCount = 1u;
    desc.albedoMips = &albedoMip;
    desc.normalMips = (normalRgba != nullptr) ? &normalMip : nullptr;
    desc.emissiveMips = (emissiveRgba != nullptr) ? &emissiveMip : nullptr;
    return UploadHD(desc, tryTieredArray);
}

int CRenderTexture::ArtArrayPlace()
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (IsHDArrayPlaced())
    {
        // Pin slot in current frame's pending batch (ADR-003 §3.2)
        TouchArraySlot();
        return ArrayLayer;
    }
    if (TexScale > 1.0f)
    {
        // HD sprites must never be copied into the 16-bit stock 1x array.
        return -1;
    }
    if (ArrayLayer < 0)
    {
        const uint32_t uploadW = (PhysicalWidth > 0) ? PhysicalWidth : Width;
        const uint32_t uploadH = (PhysicalHeight > 0) ? PhysicalHeight : Height;
        const auto place = Render_ArtArrayPlace(Texture, uploadW, uploadH);
        ArrayLayer = place.layer;
        ArrayTier = HDArrayTier_Invalid;
        ArrayTexture = (place.layer >= 0) ? place.texture : RENDER_TEXTUREHANDLE_INVALID;
        ArtU = place.u;
        ArtV = place.v;
    }
    return ArrayLayer;
#else
    return -1;
#endif
}
