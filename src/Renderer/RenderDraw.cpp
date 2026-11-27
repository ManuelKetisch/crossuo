// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2020 Everton Fernando Patitucci da Silva

#include "Renderer/RenderCommands.h"
#if defined(USE_GL3) || defined(USE_GLES)
#include "../Renderer/RenderAPI.h"
#define RENDERER_INTERNAL
#include "../Renderer/RenderInternal.h"
#include "../Renderer/RenderBatch.h"
#include "../Renderer/RenderTexture.h"
#include "../Renderer/HD2DPassHost.h"
#if defined(XUO_SDL_GPU)
#include "GPU/RenderGPUDevice.h"
#include "GPU/RenderGPUExecute.h"
#endif
#include "Debug/RenderDebug.h"
#include "../Utility/PerfMarker.h"
#include <external/gfx/gfx.h>
#include <external/gfx/hd2d_upscale.h>

// One-shot draw mode: the colorizer mode applies only to the draw that follows
// its SetDrawMode command. Without the reset, a colored draw (text, hued
// sprite) leaves the shader mode active and every later uncolored draw (gump
// decorations, frames) is rendered through the stale palette.
#include <glm/gtc/matrix_transform.hpp> // glm::translate / glm::rotate
#include <assert.h>
#include <stdio.h>  // fprintf (XUO_SCISSOR_CHECK)
#include <stdlib.h> // getenv
#include <string.h> // memcmp, memcpy
#include <deque> // deque

#define XUO_M_PI 3.14159265358979323846264338327950288
#define NORMAL_IDENTITY { 0.0f, 0.0f, 1.0f }
#define NO_LAYER -1.0f
#define MATCH_CASE_DRAW(type, cmd, state)                                                          \
    case RenderCommandType::Cmd_##type:                                                            \
    {                                                                                              \
        RenderDraw_##type(*(const type##Cmd *)cmd, state);                                         \
        cmd += sizeof(type##Cmd);                                                                  \
        break;                                                                                     \
    }

static std::deque<SetScissorCmd> s_ScissorList;

// Implemented in RenderState.cpp (MOD-033: binds standalone 2D _n/_e and syncs
// GL3 uMaterialParams for both 2D-array and standalone 2D HD draws).
void RenderState_SetMaterialState(
    RenderState *state,
    TextureType textureType,
    texture_handle_t normalTex,
    texture_handle_t emissiveTex,
    uint8_t materialFlags,
    bool forced = false);

static void BindDrawMaterialState(
    RenderState *state,
    TextureType texType,
    texture_handle_t mainTex,
    texture_handle_t cmdNormalTex,
    texture_handle_t cmdEmissiveTex,
    uint8_t cmdMaterialFlags)
{
    texture_handle_t normTex = RENDER_TEXTUREHANDLE_INVALID;
    texture_handle_t emisTex = RENDER_TEXTUREHANDLE_INVALID;
    uint8_t flags = RenderMaterial_None;

    if (texType == TextureType::TextureType_Texture2DArray)
    {
        Render_GetPairedMaterialArrays(mainTex, normTex, emisTex);
        if (normTex != RENDER_TEXTUREHANDLE_INVALID || emisTex != RENDER_TEXTUREHANDLE_INVALID)
        {
            if ((cmdMaterialFlags & RenderMaterial_Explicit) != 0u)
            {
                if ((cmdMaterialFlags & RenderMaterial_HasNormal) != 0u &&
                    normTex != RENDER_TEXTUREHANDLE_INVALID)
                {
                    flags |= RenderMaterial_HasNormal;
                    if ((cmdMaterialFlags & RenderMaterial_NormalDXT5nm) != 0u)
                    {
                        flags |= RenderMaterial_NormalDXT5nm;
                    }
                }
                if ((cmdMaterialFlags & RenderMaterial_HasEmissive) != 0u &&
                    emisTex != RENDER_TEXTUREHANDLE_INVALID)
                {
                    flags |= RenderMaterial_HasEmissive;
                }
            }
            else
            {
                if (normTex != RENDER_TEXTUREHANDLE_INVALID)
                {
                    flags |= RenderMaterial_HasNormal;
                    if (CRenderTexture::IsArrayNormalDxt5nm(mainTex))
                    {
                        flags |= RenderMaterial_NormalDXT5nm;
                    }
                }
                if (emisTex != RENDER_TEXTUREHANDLE_INVALID)
                {
                    flags |= RenderMaterial_HasEmissive;
                }
            }
        }
        RenderState_SetMaterialArrays(state, mainTex, normTex, emisTex);
        RenderState_SetMaterialState(state, texType, normTex, emisTex, flags);
        return;
    }

    if (cmdNormalTex != RENDER_TEXTUREHANDLE_INVALID ||
        cmdEmissiveTex != RENDER_TEXTUREHANDLE_INVALID ||
        (cmdMaterialFlags & RenderMaterial_Explicit) != 0u)
    {
        normTex = cmdNormalTex;
        emisTex = cmdEmissiveTex;
        if (normTex != RENDER_TEXTUREHANDLE_INVALID &&
            ((cmdMaterialFlags & RenderMaterial_HasNormal) != 0u ||
             (cmdMaterialFlags & RenderMaterial_Explicit) == 0u))
        {
            flags |= RenderMaterial_HasNormal;
            if ((cmdMaterialFlags & RenderMaterial_NormalDXT5nm) != 0u)
            {
                flags |= RenderMaterial_NormalDXT5nm;
            }
        }
        if (emisTex != RENDER_TEXTUREHANDLE_INVALID &&
            ((cmdMaterialFlags & RenderMaterial_HasEmissive) != 0u ||
             (cmdMaterialFlags & RenderMaterial_Explicit) == 0u))
        {
            flags |= RenderMaterial_HasEmissive;
        }
    }
    else
    {
        uint8_t lookupFlags = RenderMaterial_None;
        if (CRenderTexture::LookupStandaloneMaterial(mainTex, normTex, emisTex, lookupFlags))
        {
            flags = uint8_t(lookupFlags & ~RenderMaterial_Explicit);
        }
    }
    RenderState_SetTexture(state, TextureType::TextureType_Texture2D, mainTex);
    RenderState_SetMaterialState(
        state, TextureType::TextureType_Texture2D, normTex, emisTex, flags);
}

// Scissor boxes are authored in the coordinate space the caller draws in. Gump
// item code draws gump-local, so while a gump pass is active every push has to
// be shifted by that gump's draw origin. Rather than trusting every call site
// to remember (which drifted repeatedly - GUIComboBox, CGUIScissor - and clipped
// content into the wrong place), the gump layer installs a provider here and the
// renderer applies it automatically. Single choke point, cannot be forgotten.
static void (*s_scissorOriginProvider)(int *, int *) = nullptr;

void Render_SetScissorOriginProvider(void (*provider)(int *x, int *y))
{
    s_scissorOriginProvider = provider;
}

void Render_PushScissor(int x, int y, uint32_t w, uint32_t h)
{
    ScopedPerfMarker(__FUNCTION__);
    if (s_scissorOriginProvider != nullptr)
    {
        s_scissorOriginProvider(&x, &y);
    }

    // Debug guard for the coordinate-space trap this code has repeatedly fallen
    // into: while a gump pass is active, boxes are expected to be gump-local, so
    // a caller passing window-space coordinates (tight around the window origin
    // after the provider ran, or negative before it) is almost certainly in the
    // wrong space. Opt in with XUO_SCISSOR_CHECK=1; it only reports, it never
    // changes what is drawn.
    static const bool check = getenv("XUO_SCISSOR_CHECK") != nullptr;
    if (check && (x < 0 || y < 0 || w == 0 || h == 0))
    {
        static bool warned = false;
        if (!warned)
        {
            warned = true;
            fprintf(
                stderr,
                "[scissor] suspicious box (%d,%d %ux%u) - pushed while a gump pass "
                "was %s; check the coordinate space at this call site\n",
                x,
                y,
                w,
                h,
                s_scissorOriginProvider != nullptr ? "active" : "inactive");
        }
    }

    auto cmd = SetScissorCmd{ x, y, w, h };
    s_ScissorList.push_back(cmd);
    RenderAdd_SetScissor(g_renderCmdList, cmd);
}

void Render_PopScissor()
{
    ScopedPerfMarker(__FUNCTION__);
    if (!s_ScissorList.empty())
    {
        s_ScissorList.pop_back();
    }

    if (s_ScissorList.empty())
    {
        RenderAdd_DisableScissor(g_renderCmdList);
    }
    else
    {
        SetScissorCmd &cmd = s_ScissorList.back();
        RenderAdd_SetScissor(g_renderCmdList, cmd);
    }
}

bool RenderDraw_SetTexture(const SetTextureCmd &cmd, RenderState *state)
{
    return RenderState_SetTexture(state, cmd.type, cmd.texture);
}

bool RenderDraw_SetFrameBuffer(const SetFrameBufferCmd &cmd, RenderState *state)
{
    return RenderState_SetFrameBuffer(state, cmd.frameBuffer);
}

bool RenderDraw_DrawQuad(const DrawQuadCmd &cmd, RenderState *state)
{
    ScopedPerfMarker(__FUNCTION__);
    // clang-format off
    const float uv[] = {
         0.0f, cmd.v0 + cmd.v,
        cmd.u, cmd.v0 + cmd.v,
         0.0f, cmd.v0,
        cmd.u, cmd.v0,
    };
    const float v[] = {
        0.0f, float(cmd.height),
        float(cmd.width), float(cmd.height),
        0.0f, 0.0f,
        float(cmd.width), 0.0f,
    };
    const float v_mirrored[] = {
        float(cmd.width), float(cmd.height),
        0.0f, float(cmd.height),
        float(cmd.width), 0.0f,
        0.0f, 0.0f,
    };
    // clang-format on
    const auto &vb = cmd.mirrored ? v_mirrored : v;
    const auto &colRef = RenderState_ResolveColor(cmd.color, state);
    const uint32_t col =
        (((uint32_t)(colRef[0] * 255) << 0) |
         ((uint32_t)(colRef[1] * 255) << 8) |
         ((uint32_t)(colRef[2] * 255) << 16) |
         ((uint32_t)(colRef[3] * 255) << 24));

    const GenericVertex data[] = {
        { { vb[0], vb[1] }, cmd.depth, { uv[0], uv[1] }, col, NORMAL_IDENTITY, cmd.layer },
        { { vb[2], vb[3] }, cmd.depth, { uv[2], uv[3] }, col, NORMAL_IDENTITY, cmd.layer },
        { { vb[4], vb[5] }, cmd.depth, { uv[4], uv[5] }, col, NORMAL_IDENTITY, cmd.layer },
        { { vb[6], vb[7] }, cmd.depth, { uv[6], uv[7] }, col, NORMAL_IDENTITY, cmd.layer },
    };

    glm::mat4 model(1.0f);
    model = glm::translate(model, glm::vec3(state->modelTranslation[0], state->modelTranslation[1], state->modelTranslation[2]));
    model = glm::translate(model, glm::vec3(cmd.x, cmd.y, 0.0f));

    if (cmd.layer < 0)
    {
        BindDrawMaterialState(
            state,
            TextureType::TextureType_Texture2D,
            cmd.texture,
            cmd.normalTexture,
            cmd.emissiveTexture,
            cmd.materialFlags);
    }
    else
    {
        const texture_handle_t arrayTex =
            (cmd.texture != RENDER_TEXTUREHANDLE_INVALID && Render_IsArtArrayTexture(cmd.texture))
                ? cmd.texture
                : Render_ArtArrayTexture();
        BindDrawMaterialState(
            state,
            TextureType::TextureType_Texture2DArray,
            arrayTex,
            cmd.normalTexture,
            cmd.emissiveTexture,
            cmd.materialFlags);
    }
    RenderState_SetupCachedState(state, model);
    RENDER_STATE_DUMP_BEFORE(state);
    const size_t vtxOffset = Render_UploadVertices(data, 4 * sizeof(GenericVertex));
    Render_BindVertexRange(vtxOffset);
    GL_CHECK(glDrawArrays(GL_TRIANGLE_STRIP, 0, 4));
    RENDER_STATE_DUMP_AFTER(state);
    RenderDebug_CheckStateLeaks(state, "RenderDraw_DrawQuad");
    RenderState_ResetAllStates(state);

    // FIXME: FORCE RESET STATES TO AVOID GRAPHICAL ISSUES
    // Need to figure out which object is "leaking" state here
    //RenderState_SetBlendEnabled(state, false);

    return true;
}

bool RenderDraw_DrawRotatedQuad(const DrawRotatedQuadCmd &cmd, RenderState *state)
{
    ScopedPerfMarker(__FUNCTION__);
    // clang-format off
    const float uv[] = {
         0.0f, cmd.v,
        cmd.u, cmd.v,
         0.0f, 0.0f,
        cmd.u, 0.0f,
    };
    const float v[] = {
        0.0f, float(cmd.height),
        float(cmd.width), float(cmd.height),
        0.0f, 0.0f,
        float(cmd.width), 0.0f,
    };
    const float v_mirrored[] = {
        float(cmd.width), float(cmd.height),
        0.0f, float(cmd.height),
        float(cmd.width), 0.0f,
        0.0f, 0.0f,
    };
    // clang-format on
    const auto &vb = cmd.mirrored ? v_mirrored : v;
    const auto &colRef = RenderState_ResolveColor(cmd.color, state);
    const uint32_t col =
        (((uint32_t)(colRef[0] * 255) << 0) |
         ((uint32_t)(colRef[1] * 255) << 8) |
         ((uint32_t)(colRef[2] * 255) << 16) |
         ((uint32_t)(colRef[3] * 255) << 24));

    const GenericVertex data[] = {
        { { vb[0], vb[1] }, cmd.depth, { uv[0], uv[1] }, col, NORMAL_IDENTITY, NO_LAYER },
        { { vb[2], vb[3] }, cmd.depth, { uv[2], uv[3] }, col, NORMAL_IDENTITY, NO_LAYER },
        { { vb[4], vb[5] }, cmd.depth, { uv[4], uv[5] }, col, NORMAL_IDENTITY, NO_LAYER },
        { { vb[6], vb[7] }, cmd.depth, { uv[6], uv[7] }, col, NORMAL_IDENTITY, NO_LAYER },
    };

    glm::mat4 model(1.0f);
    model = glm::translate(model, glm::vec3(state->modelTranslation[0], state->modelTranslation[1], state->modelTranslation[2]));
    model = glm::translate(model, glm::vec3(cmd.x, cmd.y, 0.0f));
    model = glm::rotate(model, glm::radians(cmd.angle), glm::vec3(0.0f, 0.0f, 1.0f));

    RenderState_SetTexture(state, TextureType::TextureType_Texture2D, cmd.texture);
    RenderState_SetMaterialState(
        state,
        TextureType::TextureType_Texture2D,
        RENDER_TEXTUREHANDLE_INVALID,
        RENDER_TEXTUREHANDLE_INVALID,
        RenderMaterial_None);
    RenderState_SetupCachedState(state, model);
    RENDER_STATE_DUMP_BEFORE(state);
    const size_t vtxOffset = Render_UploadVertices(data, 4 * sizeof(GenericVertex));
    Render_BindVertexRange(vtxOffset);
    GL_CHECK(glDrawArrays(GL_TRIANGLE_STRIP, 0, 4));
    RENDER_STATE_DUMP_AFTER(state);
    RenderDebug_CheckStateLeaks(state, "RenderDraw_DrawRotatedQuad");
    RenderState_ResetAllStates(state);
    return true;
}

bool RenderDraw_DrawCharacterSitting(const DrawCharacterSittingCmd &cmd, RenderState *state)
{
    ScopedPerfMarker(__FUNCTION__);
    static const auto s_sittingCharacterOffset = 8.f;
    const auto x = (GLfloat)cmd.x;
    const auto y = (GLfloat)cmd.y;
    const float width = (float)cmd.width;
    const float height = (float)cmd.height;
    const float h03 = height * cmd.h3mod;
    const float h06 = height * cmd.h6mod;
    const float h09 = height * cmd.h9mod;
    const float widthOffset = (float)(width + s_sittingCharacterOffset);

    GenericVertex vertices[10]; // Max 10 vertices for 3 segments
    int vertexCount = 0;
    // Use actual color from state instead of hardcoded white
    const uint32_t col =
        (((uint32_t)(state->color[0] * 255) << 0) |
         ((uint32_t)(state->color[1] * 255) << 8) |
         ((uint32_t)(state->color[2] * 255) << 16) |
         ((uint32_t)(state->color[3] * 255) << 24));

    if (cmd.mirror)
    {
        if (cmd.h3mod != 0.0f)
        {
            vertices[vertexCount++] = { { width, 0.0f }, cmd.depth, { 0.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER };
            vertices[vertexCount++] = { { 0.0f, 0.0f }, cmd.depth, { 1.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER };
            vertices[vertexCount++] = { { width, h03 }, cmd.depth, { 0.0f, cmd.h3mod }, col, NORMAL_IDENTITY, NO_LAYER };
            vertices[vertexCount++] = { { 0.0f, h03 }, cmd.depth, { 1.0f, cmd.h3mod }, col, NORMAL_IDENTITY, NO_LAYER };
        }

        if (cmd.h6mod != 0.0f)
        {
            if (cmd.h3mod == 0.0f)
            {
                vertices[vertexCount++] = { { width, 0.0f }, cmd.depth, { 0.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER };
                vertices[vertexCount++] = { { 0.0f, 0.0f }, cmd.depth, { 1.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER };
            }
            vertices[vertexCount++] = { { widthOffset, h06 }, cmd.depth, { 0.0f, cmd.h6mod }, col, NORMAL_IDENTITY, NO_LAYER };
            vertices[vertexCount++] = { { s_sittingCharacterOffset, h06 }, cmd.depth, { 1.0f, cmd.h6mod }, col, NORMAL_IDENTITY, NO_LAYER };
        }

        if (cmd.h9mod != 0.0f)
        {
            if (cmd.h6mod == 0.0f)
            {
                vertices[vertexCount++] = { { widthOffset, 0.0f }, cmd.depth, { 0.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER };
                vertices[vertexCount++] = { { s_sittingCharacterOffset, 0.0f }, cmd.depth, { 1.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER };
            }
            vertices[vertexCount++] = { { widthOffset, h09 }, cmd.depth, { 0.0f, 1.0f }, col, NORMAL_IDENTITY, NO_LAYER };
            vertices[vertexCount++] = { { s_sittingCharacterOffset, h09 }, cmd.depth, { 1.0f, 1.0f }, col, NORMAL_IDENTITY, NO_LAYER };
        }
    }
    else
    {
        if (cmd.h3mod != 0.0f)
        {
            vertices[vertexCount++] = { { s_sittingCharacterOffset, 0.0f }, cmd.depth, { 0.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER };
            vertices[vertexCount++] = { { widthOffset, 0.0f }, cmd.depth, { 1.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER };
            vertices[vertexCount++] = { { s_sittingCharacterOffset, h03 }, cmd.depth, { 0.0f, cmd.h3mod }, col, NORMAL_IDENTITY, NO_LAYER };
            vertices[vertexCount++] = { { widthOffset, h03 }, cmd.depth, { 1.0f, cmd.h3mod }, col, NORMAL_IDENTITY, NO_LAYER };
        }

        if (cmd.h6mod != 0.0f)
        {
            if (cmd.h3mod == 0.0f)
            {
                vertices[vertexCount++] = { { s_sittingCharacterOffset, 0.0f }, cmd.depth, { 0.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER };
                vertices[vertexCount++] = { { widthOffset, 0.0f }, cmd.depth, { 1.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER };
            }
            vertices[vertexCount++] = { { 0.0f, h06 }, cmd.depth, { 0.0f, cmd.h6mod }, col, NORMAL_IDENTITY, NO_LAYER };
            vertices[vertexCount++] = { { width, h06 }, cmd.depth, { 1.0f, cmd.h6mod }, col, NORMAL_IDENTITY, NO_LAYER };
        }

        if (cmd.h9mod != 0.0f)
        {
            if (cmd.h6mod == 0.0f)
            {
                vertices[vertexCount++] = { { 0.0f, 0.0f }, cmd.depth, { 0.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER };
                vertices[vertexCount++] = { { width, 0.0f }, cmd.depth, { 1.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER };
            }
            vertices[vertexCount++] = { { 0.0f, h09 }, cmd.depth, { 0.0f, 1.0f }, col, NORMAL_IDENTITY, NO_LAYER };
            vertices[vertexCount++] = { { width, h09 }, cmd.depth, { 1.0f, 1.0f }, col, NORMAL_IDENTITY, NO_LAYER };
        }
    }

    if (vertexCount > 0)
    {
        glm::mat4 model(1.0f);
        model = glm::translate(model, glm::vec3(state->modelTranslation[0], state->modelTranslation[1], state->modelTranslation[2]));
        model = glm::translate(model, glm::vec3(x, y, 0.0f));

        BindDrawMaterialState(
            state,
            TextureType::TextureType_Texture2D,
            cmd.texture,
            RENDER_TEXTUREHANDLE_INVALID,
            RENDER_TEXTUREHANDLE_INVALID,
            RenderMaterial_None);
        RenderState_SetupCachedState(state, model);
        RENDER_STATE_DUMP_BEFORE(state);
        const size_t vtxOffset = Render_UploadVertices(vertices, vertexCount * sizeof(GenericVertex));
        Render_BindVertexRange(vtxOffset);
        GL_CHECK(glDrawArrays(GL_TRIANGLE_STRIP, 0, vertexCount));
        RENDER_STATE_DUMP_AFTER(state);
        RenderDebug_CheckStateLeaks(state, "RenderDraw_DrawCharacterSitting");
        RenderState_ResetAllStates(state);
    }

    return true;
}

bool RenderDraw_DrawLandTile(const DrawLandTileCmd &cmd, RenderState *state)
{
    ScopedPerfMarker(__FUNCTION__);
    const float translateX = cmd.x - 22.0f;
    const float translateY = cmd.y - 22.0f;
    const auto &rc = cmd.rect;

    // Build vertex data for land tile (triangle strip)
    const uint32_t col =
        (((uint32_t)(state->color[0] * 255) << 0) |
        ((uint32_t)(state->color[1] * 255) << 8) |
        ((uint32_t)(state->color[2] * 255) << 16) |
        ((uint32_t)(state->color[3] * 255) << 24));

    GenericVertex vertices[4] = {
        // Vertex 0: Bottom-left
        {
            {22.0f, (float)-rc.x}, cmd.depth,           // pos
            {0.0f, 0.0f},                    // uv
            col,
            {
                (float)cmd.normals[0][0],
                (float)cmd.normals[0][1],
                (float)cmd.normals[0][2]
            },                                // normal
            NO_LAYER
        },
        // Vertex 1: Top-left
        {
            {0.0f, (float)(22 - rc.y)}, cmd.depth,      // pos
            {0.0f, cmd.v},                   // uv
            col,
            {
                (float)cmd.normals[3][0],
                (float)cmd.normals[3][1],
                (float)cmd.normals[3][2]
            },
            NO_LAYER
        },
        // Vertex 2: Bottom-right
        {
            {44.0f, (float)(22 - rc.h)}, cmd.depth,      // pos
            {cmd.u, 0.0f},                   // uv
            col,
            {
                (float)cmd.normals[1][0],
                (float)cmd.normals[1][1],
                (float)cmd.normals[1][2]
            },
            NO_LAYER
        },
        // Vertex 3: Top-right
        {
            {22.0f, (float)(44 - rc.w)}, cmd.depth,      // pos
            {cmd.u, cmd.v},                  // uv
            col,
            {
                (float)cmd.normals[2][0],
                (float)cmd.normals[2][1],
                (float)cmd.normals[2][2]
            },
            NO_LAYER
        }
    };

    // Set up model matrix with translation
    glm::mat4 model(1.0f);
    model = glm::translate(model, glm::vec3(state->modelTranslation[0],
                                           state->modelTranslation[1],
                                           state->modelTranslation[2]));
    model = glm::translate(model, glm::vec3(translateX, translateY, 0.0f));

    if (cmd.layer < 0)
    {
        BindDrawMaterialState(
            state,
            TextureType::TextureType_Texture2D,
            cmd.texture,
            cmd.normalTexture,
            cmd.emissiveTexture,
            cmd.materialFlags);
    }
    else
    {
        const texture_handle_t arrayTex =
            (cmd.texture != RENDER_TEXTUREHANDLE_INVALID && Render_IsArtArrayTexture(cmd.texture))
                ? cmd.texture
                : Render_ArtArrayTexture();
        BindDrawMaterialState(
            state,
            TextureType::TextureType_Texture2DArray,
            arrayTex,
            cmd.normalTexture,
            cmd.emissiveTexture,
            cmd.materialFlags);
    }
    RenderState_SetupCachedState(state, model);
    RENDER_STATE_DUMP_BEFORE(state);
    for (auto &v : vertices)
    {
        v.layer = float(cmd.layer);
    }
    const size_t vtxOffset = Render_UploadVertices(vertices, 4 * sizeof(GenericVertex));
    Render_BindVertexRange(vtxOffset);
    GL_CHECK(glDrawArrays(GL_TRIANGLE_STRIP, 0, 4));
    RENDER_STATE_DUMP_AFTER(state);
    RenderDebug_CheckStateLeaks(state, "RenderDraw_DrawLandTile");
    RenderState_ResetAllStates(state);
    return true;
}

bool RenderDraw_DrawShadow(const DrawShadowCmd &cmd, RenderState *state)
{
    ScopedPerfMarker(__FUNCTION__);
    if (HD2DPassHost_IsActive())
    {
        // MOD-010: replaced by batched Pass 1b stencil-masked directional shadows + contact AO.
        // Preserve caller blend post-condition cleanly with zero submitted draw calls.
        if (cmd.keepBlend)
        {
            RenderState_SetBlend(
                state,
                true,
                BlendFactor::BlendFactor_SrcAlpha,
                BlendFactor::BlendFactor_OneMinusSrcAlpha,
                BlendEquation::BlendEquation_Add);
        }
        else
        {
            RenderState_SetBlendEnabled(state, false);
        }
        return true;
    }
    const auto width = (float)cmd.width;
    const auto height = cmd.height / 2.0f;
    const auto x = GLfloat(cmd.x);
    const auto translateY = GLfloat(cmd.y + height * 0.75);
    const float ratio = height / width;
    // Use actual color from state
    const uint32_t col =
        (((uint32_t)(state->color[0] * 255) << 0) |
         ((uint32_t)(state->color[1] * 255) << 8) |
         ((uint32_t)(state->color[2] * 255) << 16) |
         ((uint32_t)(state->color[3] * 255) << 24));
    GenericVertex data[4];

    if (cmd.mirror)
    {
        data[0] = { { width, height }, cmd.depth, { 0.0f, 1.0f }, col, NORMAL_IDENTITY, NO_LAYER };
        data[1] = { { 0.0f, height }, cmd.depth, { 1.0f, 1.0f }, col, NORMAL_IDENTITY, NO_LAYER };
        data[2] = { { width * (ratio + 1.0f), 0.0f }, cmd.depth, { 0.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER };
        data[3] = { { width * ratio, 0.0f }, cmd.depth, { 1.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER };
    }
    else
    {
        data[0] = { { 0.0f, height }, cmd.depth, { 0.0f, 1.0f }, col, NORMAL_IDENTITY, NO_LAYER };
        data[1] = { { width, height }, cmd.depth, { 1.0f, 1.0f }, col, NORMAL_IDENTITY, NO_LAYER };
        data[2] = { { width * ratio, 0.0f }, cmd.depth, { 0.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER };
        data[3] = { { width * (ratio + 1.0f), 0.0f }, cmd.depth, { 1.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER };
    }
    glm::mat4 model(1.0f);
    model = glm::translate(model, glm::vec3(state->modelTranslation[0], state->modelTranslation[1], state->modelTranslation[2]));
    model = glm::translate(model, glm::vec3(x, translateY, 0.0f));

    RenderState_SetTexture(state, TextureType::TextureType_Texture2D, cmd.texture);
    RenderState_SetMaterialState(
        state,
        TextureType::TextureType_Texture2D,
        RENDER_TEXTUREHANDLE_INVALID,
        RENDER_TEXTUREHANDLE_INVALID,
        RenderMaterial_None);
    RenderState_SetupCachedState(state, model);
    RENDER_STATE_DUMP_BEFORE(state);
    RenderState_SetBlend(
        state,
        true,
        BlendFactor::BlendFactor_DstColor,
        BlendFactor::BlendFactor_Zero,
        BlendEquation::BlendEquation_Add);
    const size_t vtxOffset = Render_UploadVertices(data, 4 * sizeof(GenericVertex));
    Render_BindVertexRange(vtxOffset);
    GL_CHECK(glDrawArrays(GL_TRIANGLE_STRIP, 0, 4));

    if (cmd.keepBlend)
    {
        RenderState_SetBlend(
            state,
            true,
            BlendFactor::BlendFactor_SrcAlpha,
            BlendFactor::BlendFactor_OneMinusSrcAlpha,
            BlendEquation::BlendEquation_Add);
    }
    else
    {
        RenderState_SetBlendEnabled(state, false);
    }
    RENDER_STATE_DUMP_AFTER(state);
    RenderDebug_CheckStateLeaks(state, "RenderDraw_DrawShadow");
    RenderState_ResetAllStates(state);
    return true;
}

bool RenderDraw_DrawCircle(const DrawCircleCmd &cmd, RenderState *state)
{
    ScopedPerfMarker(__FUNCTION__);
    const float pi = (float)XUO_M_PI * 2.0f;
    const auto radius = cmd.radius;
    // Build circle vertices (triangle fan: center + perimeter)
    const int segments = 361; // 0 to 360 degrees
    GenericVertex vertices[segments + 1];
    // Use actual color from state instead of hardcoded white
    const uint32_t centerColor =
        (((uint32_t)(state->color[0] * 255) << 0) |
         ((uint32_t)(state->color[1] * 255) << 8) |
         ((uint32_t)(state->color[2] * 255) << 16) |
         ((uint32_t)(state->color[3] * 255) << 24));
    // Edge color: black if gradient mode is on, otherwise use state color
    const uint32_t edgeColor = cmd.gradientMode != 0 ? 0x00000000 : centerColor;

    // Center vertex
    vertices[0] = { { 0.0f, 0.0f }, 0.0f, { 0.5f, 0.5f }, centerColor, NORMAL_IDENTITY, NO_LAYER };

    // Perimeter vertices
    for (int i = 0; i <= 360; i++)
    {
        float a = (i / 180.0f) * pi;
        vertices[i + 1] = { { float(cos(a) * radius), float(sin(a) * radius) }, 0.0f, { 0.5f, 0.5f }, edgeColor, NORMAL_IDENTITY, NO_LAYER };
    }

    glm::mat4 model(1.0f);
    model = glm::translate(model, glm::vec3(state->modelTranslation[0], state->modelTranslation[1], state->modelTranslation[2]));
    model = glm::translate(model, glm::vec3(cmd.x, cmd.y, 0.0f));

    RenderState_SetTexture(state, TextureType::TextureType_Texture2D, _whiteTex);
    RenderState_SetMaterialState(
        state,
        TextureType::TextureType_Texture2D,
        RENDER_TEXTUREHANDLE_INVALID,
        RENDER_TEXTUREHANDLE_INVALID,
        RenderMaterial_None);
    RenderState_SetupCachedState(state, model);
    RENDER_STATE_DUMP_BEFORE(state);
    const size_t vtxOffset = Render_UploadVertices(vertices, (segments + 1) * sizeof(GenericVertex));
    Render_BindVertexRange(vtxOffset);
    GL_CHECK(glDrawArrays(GL_TRIANGLE_FAN, 0, segments + 1));
    RENDER_STATE_DUMP_AFTER(state);
    RenderDebug_CheckStateLeaks(state, "RenderDraw_DrawCircle");
    RenderState_ResetAllStates(state);
    return true;
}

bool RenderDraw_DrawUntexturedQuad(const DrawUntexturedQuadCmd &cmd, RenderState *state)
{
    ScopedPerfMarker(__FUNCTION__);
    const auto &colRef = RenderState_ResolveColor(cmd.color, state);
    const uint32_t col =
        (uint32_t(colRef[0] * 255.f) |
         (uint32_t(colRef[1] * 255.f) << 8) |
         (uint32_t(colRef[2] * 255.f) << 16) |
         (uint32_t(colRef[3] * 255.f) << 24));

    const GenericVertex data[] = {
        { { 0.0f, float(cmd.height) }, 0.0f, { 0.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER },
        { { float(cmd.width), float(cmd.height) }, 0.0f, { 0.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER },
        { { 0.0f, 0.0f }, 0.0f, { 0.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER },
        { { float(cmd.width), 0.0f }, 0.0f, { 0.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER },
    };

    glm::mat4 model(1.0f);
    model = glm::translate(model, glm::vec3(state->modelTranslation[0], state->modelTranslation[1], state->modelTranslation[2]));
    model = glm::translate(model, glm::vec3(cmd.x, cmd.y, 0.0f));

    RenderState_SetTexture(state, TextureType::TextureType_Texture2D, _whiteTex);
    RenderState_SetMaterialState(
        state,
        TextureType::TextureType_Texture2D,
        RENDER_TEXTUREHANDLE_INVALID,
        RENDER_TEXTUREHANDLE_INVALID,
        RenderMaterial_None);
    RenderState_SetupCachedState(state, model);
    RENDER_STATE_DUMP_BEFORE(state);
    const size_t vtxOffset = Render_UploadVertices(data, 4 * sizeof(GenericVertex));
    Render_BindVertexRange(vtxOffset);
    GL_CHECK(glDrawArrays(GL_TRIANGLE_STRIP, 0, 4));
    RENDER_STATE_DUMP_AFTER(state);
    RenderDebug_CheckStateLeaks(state, "RenderDraw_DrawUntexturedQuad");
    RenderState_ResetAllStates(state);
    return true;
}

bool RenderDraw_DrawLine(const DrawLineCmd &cmd, RenderState *state)
{
    ScopedPerfMarker(__FUNCTION__);

    RenderState_SetBlend(
        state,
        true,
        BlendFactor::BlendFactor_SrcAlpha,
        BlendFactor::BlendFactor_OneMinusSrcAlpha,
        BlendEquation::BlendEquation_Add);

    const auto &colRef = RenderState_ResolveColor(cmd.color, state);
    const uint32_t col =
        (((uint32_t)(colRef[0] * 255) << 0) |
         ((uint32_t)(colRef[1] * 255) << 8) |
         ((uint32_t)(colRef[2] * 255) << 16) |
         ((uint32_t)(colRef[3] * 255) << 24));

    const GenericVertex data[] = {
        { { float(cmd.x0), float(cmd.y0) }, 0.0f, { 0.0f, 0.0f }, col, NORMAL_IDENTITY, NO_LAYER },
        { { float(cmd.x1), float(cmd.y1) }, 0.0f, { 1.0f, 1.0f }, col, NORMAL_IDENTITY, NO_LAYER },
    };

    glm::mat4 model(1.0f);
    model = glm::translate(model, glm::vec3(state->modelTranslation[0], state->modelTranslation[1], state->modelTranslation[2]));

    RenderState_SetTexture(state, TextureType::TextureType_Texture2D, _whiteTex);
    RenderState_SetMaterialState(
        state,
        TextureType::TextureType_Texture2D,
        RENDER_TEXTUREHANDLE_INVALID,
        RENDER_TEXTUREHANDLE_INVALID,
        RenderMaterial_None);
    RenderState_SetupCachedState(state, model);
    RENDER_STATE_DUMP_BEFORE(state);
    const size_t vtxOffset = Render_UploadVertices(data, 2 * sizeof(GenericVertex));
    Render_BindVertexRange(vtxOffset);
    GL_CHECK(glDrawArrays(GL_LINES, 0, 2));
    RenderState_SetBlendEnabled(state, false);
    RENDER_STATE_DUMP_AFTER(state);
    RenderDebug_CheckStateLeaks(state, "RenderDraw_DrawLine");
    RenderState_ResetAllStates(state);
    return true;
}

bool RenderDraw_AlphaTest(const AlphaTestCmd &cmd, RenderState *state)
{
    return RenderState_SetAlphaTest(state, true, cmd.func, cmd.ref);
}

bool RenderDraw_DisableAlphaTest(const DisableAlphaTestCmd &, RenderState *state)
{
    return RenderState_SetAlphaTest(state, false, AlphaTestFunc::AlphaTestFunc_Invalid, 0.f);
}

bool RenderDraw_BlendState(const BlendStateCmd &cmd, RenderState *state)
{
    return RenderState_SetBlend(state, true, cmd.src, cmd.dst, cmd.equation);
}

bool RenderDraw_DisableBlendState(const DisableBlendStateCmd &, RenderState *state)
{
    return RenderState_SetBlendEnabled(state, false);
}

bool RenderDraw_FlushState(const FlushStateCmd &cmd, RenderState *state)
{
    return RenderState_FlushState(state);
}

bool RenderDraw_SetViewParams(const SetViewParamsCmd &cmd, RenderState *state)
{
    return RenderState_SetViewParams(
        state,
        cmd.scene_x,
        cmd.scene_y,
        cmd.scene_width,
        cmd.scene_height,
        cmd.window_width,
        cmd.window_height,
        cmd.camera_nearZ,
        cmd.camera_farZ,
        cmd.scene_scale,
        cmd.proj_flipped_y);
}

bool RenderDraw_SetModelViewTranslation(const SetModelViewTranslationCmd &cmd, RenderState *state)
{
    return RenderState_SetModelViewTranslation(state, cmd.pos);
}

bool RenderDraw_SetScissor(const SetScissorCmd &cmd, RenderState *state)
{
    return RenderState_SetScissor(state, true, cmd.x, cmd.y, cmd.width, cmd.height);
}

bool RenderDraw_DisableScissor(const DisableScissorCmd &cmd, RenderState *state)
{
    return RenderState_SetScissor(state, false, 0, 0, 0, 0);
}

bool RenderDraw_StencilState(const StencilStateCmd &cmd, RenderState *state)
{
    return RenderState_SetStencil(
        state, true, cmd.func, cmd.ref, cmd.mask, cmd.stencilFail, cmd.depthFail, cmd.bothFail);
}

bool RenderDraw_DisableStencilState(const DisableStencilStateCmd &, RenderState *state)
{
    return RenderState_SetStencilEnabled(state, false);
}

bool RenderDraw_EnableStencilState(const EnableStencilStateCmd &, RenderState *state)
{
    return RenderState_SetStencilEnabled(state, true);
}

bool RenderDraw_DepthState(const DepthStateCmd &cmd, RenderState *state)
{
    return RenderState_SetDepth(state, true, cmd.func);
}

bool RenderDraw_DisableDepthState(const DisableDepthStateCmd &, RenderState *state)
{
    return RenderState_SetDepthEnabled(state, false);
}

bool RenderDraw_EnableDepthState(const EnableDepthStateCmd &, RenderState *state)
{
    return RenderState_SetDepthEnabled(state, true);
}

bool RenderDraw_DepthMask(const DepthMaskCmd &cmd, RenderState *state)
{
    (void)state;
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return true;
    }
#endif
    ScopedPerfMarker(__FUNCTION__);
    GL_CHECK(glDepthMask(cmd.writeEnabled ? GL_TRUE : GL_FALSE));
    return true;
}

bool RenderDraw_CustomPass(const CustomPassCmd &cmd, RenderState *state)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return true;
    }
#endif
    ScopedPerfMarker(__FUNCTION__);
    RenderBatch_Flush(state);
    if (cmd.callback != nullptr)
    {
        cmd.callback(cmd.userData);
    }
    RenderBatch_Flush(state);
    if (cmd.invalidateState)
    {
        GL_CHECK(glActiveTexture(GL_TEXTURE0));
        const float savedOffscreenPixelScale =
            (state != nullptr && state->framebuffer.handle != RENDER_FRAMEBUFFER_INVALID &&
             state->framebuffer.handle != 0)
                ? state->pixelScale
                : 1.0f;
        RenderState_InvalidateCache();
        RenderState_FlushState(state);
        if (state != nullptr)
        {
            if (state->framebuffer.handle != RENDER_FRAMEBUFFER_INVALID &&
                state->framebuffer.handle != 0)
            {
                state->pixelScale = hd2d_pixel_scale_clamp(savedOffscreenPixelScale);
            }
            const int vpW = state->viewport.right - state->viewport.left;
            const int vpH = state->viewport.sceneHeight;
            if (vpW > 0 && vpH > 0)
            {
                const float ps = hd2d_pixel_scale_clamp(state->pixelScale);
                if (state->framebuffer.handle != RENDER_FRAMEBUFFER_INVALID &&
                    state->framebuffer.handle != 0)
                {
                    GL_CHECK(glViewport(
                        int(state->viewportUniform[0]),
                        int(state->viewportUniform[1]),
                        hd2d_pixel_scale_round(vpW, ps),
                        hd2d_pixel_scale_round(vpH, ps)));
                }
                else
                {
                    int physVp[4] = { 0, 0, 0, 0 };
                    hd2d_pixel_scale_rect(
                        state->viewport.left, state->viewport.bottom, vpW, vpH, ps, physVp);
                    GL_CHECK(glViewport(physVp[0], physVp[1], physVp[2], physVp[3]));
                }
            }
            // Re-apply scissor after glViewport is restored so Y-flip always reads the
            // restored active-target viewport rather than any viewport left by the pass.
            RenderState_SetScissor(
                state,
                state->scissor.enabled,
                state->scissor.x,
                state->scissor.y,
                state->scissor.width,
                state->scissor.height,
                true);
            if (state->pipeline.program == RENDER_SHADERPROGRAM_INVALID ||
                state->pipeline.program == 0 ||
                state->pipeline.program == (shaderprogram_handle_t)_pProg)
            {
                GL_CHECK(glUniformMatrix4fv(_uProjectionView, 1, GL_FALSE, state->projection));
                GL_CHECK(glUniform2f(
                    _uViewport, state->viewportUniform[0], state->viewportUniform[1]));
                GL_CHECK(glUniform3f(
                    _uCircleTrans,
                    state->circleTrans[0],
                    state->circleTrans[1],
                    state->circleTrans[2]));
                GL_CHECK(glUniform1fv(_uColors, 96, state->currentColors));
            }
        }
        const texture_handle_t artArr = Render_ArtArrayTexture();
        if (artArr != RENDER_TEXTUREHANDLE_INVALID && artArr != 0 &&
            glctx_caps_get()->has_sampler_array)
        {
            RenderState_SetTexture(state, TextureType::TextureType_Texture2DArray, artArr, true);
        }
    }
    return true;
}

bool RenderDraw_SetColorMask(const SetColorMaskCmd &cmd, RenderState *state)
{
    return RenderState_SetColorMask(state, cmd.mask);
}

bool RenderDraw_SetDrawMode(const SetDrawModeCmd &cmd, RenderState *state)
{
    return RenderState_SetDrawMode(state, cmd.drawMode);
}

bool RenderDraw_SetColor(const SetColorCmd &cmd, RenderState *state)
{
    return RenderState_SetColor(state, cmd.color);
}

bool RenderDraw_SetClearColor(const SetClearColorCmd &cmd, RenderState *state)
{
    return RenderState_SetClearColor(state, cmd.color);
}

bool RenderDraw_SetCircleTrans(const SetCircleTransCmd &cmd, RenderState *state)
{
    return RenderState_SetCircleTrans(state, cmd.x, cmd.y, cmd.radius);
}

bool RenderDraw_SetColorPalette(const SetColorPaletteCmd &cmd, RenderState *state)
{
    return RenderState_SetColorPalette(state, cmd.palette);
}

bool RenderDraw_ClearRT(const ClearRTCmd &cmd, RenderState *)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return true;
    }
#endif
    auto mask = (cmd.clearMask & ClearRT::ClearRT_Color) == ClearRT::ClearRT_Color ?
                    GL_COLOR_BUFFER_BIT :
                    0;
    mask |= (cmd.clearMask & ClearRT::ClearRT_Depth) == ClearRT::ClearRT_Depth ?
                GL_DEPTH_BUFFER_BIT :
                0;
    mask |= (cmd.clearMask & ClearRT::ClearRT_Stencil) == ClearRT::ClearRT_Stencil ?
                GL_STENCIL_BUFFER_BIT :
                0;
    glClear(mask);

    return true;
}

bool RenderDraw_ShaderUniform(const ShaderUniformCmd &cmd, RenderState *state)
{
    return RenderState_SetShaderUniform(state, cmd.id, cmd.value.data, cmd.uniform_type);
}

bool RenderDraw_ShaderLargeUniform(const ShaderLargeUniformCmd &cmd, RenderState *state)
{
    return RenderState_SetShaderLargeUniform(state, cmd.id, cmd.value, cmd.count, cmd.uniform_type);
}

bool RenderDraw_ShaderPipeline(const ShaderPipelineCmd &cmd, RenderState *state)
{
    return RenderState_SetShaderPipeline(state, cmd.pipeline);
}

bool RenderDraw_DisableShaderPipeline(const DisableShaderPipelineCmd &cmd, RenderState *state)
{
    return RenderState_DisableShaderPipeline(state);
}

bool RenderDraw_GetFrameBufferPixels(const GetFrameBufferPixelsCmd &cmd, RenderState *state)
{
    (void)state;
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return false;
    }
#endif
    const auto format = GL_UNSIGNED_BYTE;
    const size_t bpp = 4;
    const size_t neededSize = size_t(cmd.width) * size_t(cmd.height) * bpp;
    assert(cmd.dataSize >= neededSize);
    if (cmd.data == nullptr || cmd.width == 0 || cmd.height == 0 || cmd.dataSize < neededSize)
    {
        return false;
    }

    // Callers pass physical drawable coordinates (already scaled for Retina HiDPI
    // in CScreenshotBuilder::GetScenePixels); flip Y from top-left to OpenGL bottom-left.
    const int needed_height = cmd.y + int(cmd.height);
    const int bottom = int(cmd.window_height) - needed_height;

    GLint savedPackAlign = 4;
    GL_CHECK(glGetIntegerv(GL_PACK_ALIGNMENT, &savedPackAlign));
    if (savedPackAlign != 4)
    {
        GL_CHECK(glPixelStorei(GL_PACK_ALIGNMENT, 4));
    }
    GL_CHECK(glReadPixels(cmd.x, bottom, cmd.width, cmd.height, GL_RGBA, format, cmd.data));
    if (savedPackAlign != 4)
    {
        GL_CHECK(glPixelStorei(GL_PACK_ALIGNMENT, savedPackAlign));
    }

    return true;
}

bool RenderDraw_PushDebugMarker(const PushDebugMarkerCmd &cmd, RenderState *state)
{
    (void)state;
#if defined(USE_GL3)
    // markers are recorded for the frame dumps but the GL debug group calls
    // (3.3k/frame) only run when explicitly requested - they are pure overhead
    // otherwise
    static const bool markers = getenv("XUO_RENDER_MARKERS") != nullptr;
    if (markers)
    {
        glPushDebugGroup(GL_DEBUG_SOURCE_APPLICATION, OGL_USERPERFMARKERS_ID, -1, cmd.label);
    }
#else
    (void)cmd;
#endif
    return true;
}

bool RenderDraw_PopDebugMarker(const PopDebugMarkerCmd &cmd, RenderState *state)
{
    (void)state;
#if defined(USE_GL3)
    static const bool markers = getenv("XUO_RENDER_MARKERS") != nullptr;
    if (markers)
    {
        glPopDebugGroup();
    }
#else
    (void)cmd;
#endif
    return true;
}

bool RenderDraw_Execute(RenderCmdList *cmdList)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return RenderGPUExecute_Execute(cmdList);
    }
#endif
    if (cmdList->immediateMode)
    {
        return false;
    }

    char *cmd = cmdList->data;
    uint32_t remainingCmdSize = cmdList->size - cmdList->remainingSize;
    char *listEnd = cmd + remainingCmdSize;

    while (cmd < listEnd)
    {
        RenderCommandType type = *(RenderCommandType *)cmd;
        cmd += sizeof(type);
        switch (type)
        {
            MATCH_CASE_DRAW(DrawQuad, cmd, &cmdList->state)
            MATCH_CASE_DRAW(DrawRotatedQuad, cmd, &cmdList->state)
            MATCH_CASE_DRAW(DrawCharacterSitting, cmd, &cmdList->state)
            MATCH_CASE_DRAW(DrawLandTile, cmd, &cmdList->state)
            MATCH_CASE_DRAW(DrawShadow, cmd, &cmdList->state)
            MATCH_CASE_DRAW(DrawCircle, cmd, &cmdList->state)
            MATCH_CASE_DRAW(DrawUntexturedQuad, cmd, &cmdList->state)
            MATCH_CASE_DRAW(DrawLine, cmd, &cmdList->state)
            MATCH_CASE_DRAW(ClearRT, cmd, &cmdList->state)

            MATCH_CASE_DRAW(FlushState, cmd, &cmdList->state)
            MATCH_CASE_DRAW(SetTexture, cmd, &cmdList->state)
            MATCH_CASE_DRAW(SetFrameBuffer, cmd, &cmdList->state)
            MATCH_CASE_DRAW(AlphaTest, cmd, &cmdList->state)
            MATCH_CASE_DRAW(SetDrawMode, cmd, &cmdList->state)
            MATCH_CASE_DRAW(BlendState, cmd, &cmdList->state)
            MATCH_CASE_DRAW(DisableBlendState, cmd, &cmdList->state)
            MATCH_CASE_DRAW(StencilState, cmd, &cmdList->state)
            MATCH_CASE_DRAW(DisableStencilState, cmd, &cmdList->state)
            MATCH_CASE_DRAW(EnableStencilState, cmd, &cmdList->state)
            MATCH_CASE_DRAW(DepthState, cmd, &cmdList->state)
            MATCH_CASE_DRAW(DisableDepthState, cmd, &cmdList->state)
            MATCH_CASE_DRAW(EnableDepthState, cmd, &cmdList->state)
            MATCH_CASE_DRAW(SetColorMask, cmd, &cmdList->state)
            MATCH_CASE_DRAW(SetColor, cmd, &cmdList->state)
            MATCH_CASE_DRAW(SetClearColor, cmd, &cmdList->state)
            MATCH_CASE_DRAW(SetColorPalette, cmd, &cmdList->state)
            MATCH_CASE_DRAW(SetCircleTrans, cmd, &cmdList->state)
            MATCH_CASE_DRAW(SetViewParams, cmd, &cmdList->state)
            MATCH_CASE_DRAW(SetModelViewTranslation, cmd, &cmdList->state)
            MATCH_CASE_DRAW(SetScissor, cmd, &cmdList->state)
            MATCH_CASE_DRAW(DisableScissor, cmd, &cmdList->state)

            MATCH_CASE_DRAW(ShaderUniform, cmd, &cmdList->state)
            MATCH_CASE_DRAW(ShaderLargeUniform, cmd, &cmdList->state)
            MATCH_CASE_DRAW(ShaderPipeline, cmd, &cmdList->state)
            MATCH_CASE_DRAW(DisableShaderPipeline, cmd, &cmdList->state)

            MATCH_CASE_DRAW(GetFrameBufferPixels, cmd, &cmdList->state)
            MATCH_CASE_DRAW(PushDebugMarker, cmd, &cmdList->state)
            MATCH_CASE_DRAW(PopDebugMarker, cmd, &cmdList->state)
            MATCH_CASE_DRAW(DepthMask, cmd, &cmdList->state)
            MATCH_CASE_DRAW(CustomPass, cmd, &cmdList->state)

            default:
                assert(false);
                break;
        }
    }

    return true;
}
#endif // #if defined(USE_GL3) || defined(USE_GLES)
