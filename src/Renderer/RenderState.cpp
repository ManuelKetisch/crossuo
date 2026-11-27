// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2020 Everton Fernando Patitucci da Silva

#include "glm/ext/matrix_float4x4.hpp"
#if defined(USE_GL3) || defined(USE_GLES)
#include "../Renderer/RenderAPI.h"
#define RENDERER_INTERNAL
#include "../Renderer/RenderInternal.h"
#include "../Renderer/HD2DPassHost.h"
#include "../Renderer/HD2DShadows.h"
#if defined(XUO_SDL_GPU)
#include "GPU/RenderGPUDevice.h"
#endif
#include "Debug/RenderDebug.h"
#include "Debug/GLTextureTracker.h"
#include "../Utility/PerfMarker.h"
#include <external/gfx/gfx.h>
#include <external/gfx/hd2d_upscale.h>
#include <glm/gtc/type_ptr.hpp>
#include <glm/ext/matrix_clip_space.hpp>
#include <assert.h>
#include <string.h> // memcmp, memcpy

// Exact float comparison for render-state caching lives in RenderInternal.h
// (f32eq): the batch key and the render-state cache must use the same one.
#define countof(xarray) (sizeof(xarray) / sizeof(xarray[0]))

// Implemented in HD2DLighting.cpp (MOD-033 dominant point light for _n/_e shading)
void HD2DLighting_GetDominantLightUniforms(float outDirAndWeight[4], float outColorAndSpec[4]);
extern "C" {
const char *shader_src_vertex(void);
const char *shader_src_fragment_hd_material(void);
}

// Lifted file-scope GL binding/uniform caches so RenderState_InvalidateCache()
// can cleanly reset them after external/post-process passes touch raw GL state.
static GLuint s_cachedVAO = 0;
static GLuint s_cachedVBO = 0;
static int s_cachedAlphaTestEnabled = -1;
static float s_cachedAlphaRef = -1.0f;
static bool s_cachedSunValid = false;
static float s_cachedSunDir[3] = { -1.0f, -1.0f, 0.5f };
static bool s_cachedRimValid = false;
static float s_cachedRimLight[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
// Cached GL_TEXTURE_2D_ARRAY bindings for Unit 1 (albedo), Unit 2 (_n), Unit 3 (_e)
static texture_handle_t s_cachedArrayUnit1 = RENDER_TEXTUREHANDLE_INVALID;
static texture_handle_t s_cachedArrayUnit2 = RENDER_TEXTUREHANDLE_INVALID;
static texture_handle_t s_cachedArrayUnit3 = RENDER_TEXTUREHANDLE_INVALID;
// Dedicated GL3 HD material shader program (MOD-033: 3-array albedo/_n/_e + standalone 2D _n/_e)
// kept separate from stock _pProg so RenderInternal init draw never hits GL 4.1 unit-0 sampler
// type collisions, and stock 1x sprites incur zero overhead.
static texture_handle_t s_cached2DUnit4 = RENDER_TEXTUREHANDLE_INVALID;
static texture_handle_t s_cached2DUnit5 = RENDER_TEXTUREHANDLE_INVALID;
static GLuint s_neutralNormal2D = 0;
static GLuint s_neutralEmissive2D = 0;
static ShaderPipeline s_hdMatPipeline = {};
static bool s_hdMatReady = false;
static bool s_hdMatFailed = false;
static GLint s_hdMatProjLoc = -1;
static GLint s_hdMatModelLoc = -1;
static GLint s_hdMatAlphaEnLoc = -1;
static GLint s_hdMatAlphaRefLoc = -1;
static GLint s_hdMatDrawModeLoc = -1;
static GLint s_hdMatColorsLoc = -1;
static GLint s_hdMatViewportLoc = -1;
static GLint s_hdMatCircleLoc = -1;
static GLint s_hdMatSunLoc = -1;
static GLint s_hdMatRimLoc = -1;
static GLint s_hdMatParamsLoc = -1;
static GLint s_hdMatDomDirLoc = -1;
static GLint s_hdMatDomColLoc = -1;
static float s_desiredMaterialParams[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

static void EnsureNeutralMaterial2DTextures()
{
    if (s_neutralNormal2D != 0 && s_neutralEmissive2D != 0)
    {
        return;
    }
    GLint savedActive = GL_TEXTURE0;
    GLint savedTex2D = 0;
    GL_CHECK(glGetIntegerv(GL_ACTIVE_TEXTURE, &savedActive));
    GL_CHECK(glGetIntegerv(GL_TEXTURE_BINDING_2D, &savedTex2D));
    if (s_neutralNormal2D == 0)
    {
        const uint8_t flatNormal[4] = { 128u, 128u, 255u, 255u };
        GL_CHECK(glGenTextures(1, &s_neutralNormal2D));
        GL_CHECK(glBindTexture(GL_TEXTURE_2D, s_neutralNormal2D));
        GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
        GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
        GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
        GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
        GL_CHECK(glTexImage2D(
            GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, flatNormal));
    }
    if (s_neutralEmissive2D == 0)
    {
        const uint8_t zeroEmis[4] = { 0u, 0u, 0u, 255u };
        GL_CHECK(glGenTextures(1, &s_neutralEmissive2D));
        GL_CHECK(glBindTexture(GL_TEXTURE_2D, s_neutralEmissive2D));
        GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
        GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
        GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
        GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
        GL_CHECK(glTexImage2D(
            GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, zeroEmis));
    }
    GL_CHECK(glBindTexture(GL_TEXTURE_2D, (GLuint)savedTex2D));
    GL_CHECK(glActiveTexture((GLenum)savedActive));
}

static bool EnsureHDMaterialProgramReady()
{
    if (s_hdMatReady && s_hdMatPipeline.program != RENDER_SHADERPROGRAM_INVALID &&
        s_hdMatPipeline.program != 0)
    {
        return true;
    }
    if (s_hdMatFailed)
    {
        return false;
    }

    const char *vsSrc = shader_src_vertex();
    const char *fsSrc = shader_src_fragment_hd_material();
    if (vsSrc == nullptr || fsSrc == nullptr)
    {
        s_hdMatFailed = true;
        return false;
    }

    // Compile/link without triggering Render_CreateShaderPipeline's glValidateProgram before
    // sampler units 2..5 are assigned (assign units 0..5 right after linking!).
    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    GL_CHECK(glShaderSource(vs, 1, &vsSrc, nullptr));
    GL_CHECK(glCompileShader(vs));
    GLint ok = GL_FALSE;
    GL_CHECK(glGetShaderiv(vs, GL_COMPILE_STATUS, &ok));
    if (ok == GL_FALSE)
    {
        glDeleteShader(vs);
        s_hdMatFailed = true;
        return false;
    }

    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    GL_CHECK(glShaderSource(fs, 1, &fsSrc, nullptr));
    GL_CHECK(glCompileShader(fs));
    ok = GL_FALSE;
    GL_CHECK(glGetShaderiv(fs, GL_COMPILE_STATUS, &ok));
    if (ok == GL_FALSE)
    {
        glDeleteShader(vs);
        glDeleteShader(fs);
        s_hdMatFailed = true;
        return false;
    }

    GLuint prog = glCreateProgram();
    GL_CHECK(glAttachShader(prog, vs));
    GL_CHECK(glAttachShader(prog, fs));
    GL_CHECK(glLinkProgram(prog));
    ok = GL_FALSE;
    GL_CHECK(glGetProgramiv(prog, GL_LINK_STATUS, &ok));
    if (ok == GL_FALSE)
    {
        glDeleteProgram(prog);
        glDeleteShader(vs);
        glDeleteShader(fs);
        s_hdMatFailed = true;
        return false;
    }

    GLint savedProg = 0;
    GL_CHECK(glGetIntegerv(GL_CURRENT_PROGRAM, &savedProg));
    GL_CHECK(glUseProgram(prog));

    const GLint locTex = glGetUniformLocation(prog, "uTex");
    const GLint locArr = glGetUniformLocation(prog, "uTexArray");
    const GLint locNormArr = glGetUniformLocation(prog, "uNormalArray");
    const GLint locEmisArr = glGetUniformLocation(prog, "uEmissiveArray");
    const GLint locNorm2D = glGetUniformLocation(prog, "uNormalTex");
    const GLint locEmis2D = glGetUniformLocation(prog, "uEmissiveTex");
    if (locTex >= 0) GL_CHECK(glUniform1i(locTex, 0));
    if (locArr >= 0) GL_CHECK(glUniform1i(locArr, 1));
    if (locNormArr >= 0) GL_CHECK(glUniform1i(locNormArr, 2));
    if (locEmisArr >= 0) GL_CHECK(glUniform1i(locEmisArr, 3));
    if (locNorm2D >= 0) GL_CHECK(glUniform1i(locNorm2D, 4));
    if (locEmis2D >= 0) GL_CHECK(glUniform1i(locEmis2D, 5));

    s_hdMatProjLoc = glGetUniformLocation(prog, "uProjectionView");
    s_hdMatModelLoc = glGetUniformLocation(prog, "uModel");
    s_hdMatAlphaEnLoc = glGetUniformLocation(prog, "uAlphaTestEnabled");
    s_hdMatAlphaRefLoc = glGetUniformLocation(prog, "uAlphaRef");
    s_hdMatDrawModeLoc = glGetUniformLocation(prog, "drawMode");
    s_hdMatColorsLoc = glGetUniformLocation(prog, "colors");
    s_hdMatViewportLoc = glGetUniformLocation(prog, "uViewport");
    s_hdMatCircleLoc = glGetUniformLocation(prog, "uCircleTrans");
    s_hdMatSunLoc = glGetUniformLocation(prog, "uSunDir");
    s_hdMatRimLoc = glGetUniformLocation(prog, "uRimLight");
    s_hdMatParamsLoc = glGetUniformLocation(prog, "uMaterialParams");
    s_hdMatDomDirLoc = glGetUniformLocation(prog, "uDomLightDir");
    s_hdMatDomColLoc = glGetUniformLocation(prog, "uDomLightColor");

    EnsureNeutralMaterial2DTextures();
    GL_CHECK(glActiveTexture(GL_TEXTURE4));
    GL_CHECK(glBindTexture(GL_TEXTURE_2D, s_neutralNormal2D));
    s_cached2DUnit4 = s_neutralNormal2D;
    GL_CHECK(glActiveTexture(GL_TEXTURE5));
    GL_CHECK(glBindTexture(GL_TEXTURE_2D, s_neutralEmissive2D));
    s_cached2DUnit5 = s_neutralEmissive2D;
    GL_CHECK(glActiveTexture(GL_TEXTURE0));
    GL_CHECK(glUseProgram((GLuint)savedProg));

    s_hdMatPipeline.program = prog;
    s_hdMatPipeline.shaders[ShaderStage::ShaderStage_VertexShader] = vs;
    s_hdMatPipeline.shaders[ShaderStage::ShaderStage_FragmentShader] = fs;
    s_hdMatReady = true;
    return true;
}

static inline bool HasCustomShaderPipeline(const RenderState *state)
{
    return state != nullptr &&
           state->pipeline.program != RENDER_SHADERPROGRAM_INVALID &&
           state->pipeline.program != 0 &&
           state->pipeline.program != (shaderprogram_handle_t)_pProg;
}

void RenderState_NotifyArrayUnit1Bound(texture_handle_t texture)
{
    s_cachedArrayUnit1 = texture;
}

void RenderState_InvalidateArrayUnits()
{
    s_cachedArrayUnit1 = RENDER_TEXTUREHANDLE_INVALID;
    s_cachedArrayUnit2 = RENDER_TEXTUREHANDLE_INVALID;
    s_cachedArrayUnit3 = RENDER_TEXTUREHANDLE_INVALID;
}

void RenderState_InvalidateCache()
{
    s_cachedVAO = 0;
    s_cachedVBO = 0;
    s_cachedAlphaTestEnabled = -1;
    s_cachedAlphaRef = -1.0f;
    s_cachedSunValid = false;
    s_cachedRimValid = false;
    s_desiredMaterialParams[0] = 0.0f;
    s_desiredMaterialParams[1] = 0.0f;
    s_desiredMaterialParams[2] = 0.0f;
    s_desiredMaterialParams[3] = 0.0f;
    s_cachedArrayUnit1 = RENDER_TEXTUREHANDLE_INVALID;
    s_cachedArrayUnit2 = RENDER_TEXTUREHANDLE_INVALID;
    s_cachedArrayUnit3 = RENDER_TEXTUREHANDLE_INVALID;
    s_cached2DUnit4 = RENDER_TEXTUREHANDLE_INVALID;
    s_cached2DUnit5 = RENDER_TEXTUREHANDLE_INVALID;
    if (_pProg == 0)
    {
        if (SDL_GL_GetCurrentContext() != nullptr)
        {
            if (s_hdMatPipeline.program != RENDER_SHADERPROGRAM_INVALID &&
                s_hdMatPipeline.program != 0)
            {
                glDeleteProgram(s_hdMatPipeline.program);
            }
            if (s_hdMatPipeline.shaders[ShaderStage::ShaderStage_VertexShader] !=
                    RENDER_SHADERHANDLE_INVALID &&
                s_hdMatPipeline.shaders[ShaderStage::ShaderStage_VertexShader] != 0)
            {
                glDeleteShader(s_hdMatPipeline.shaders[ShaderStage::ShaderStage_VertexShader]);
            }
            if (s_hdMatPipeline.shaders[ShaderStage::ShaderStage_FragmentShader] !=
                    RENDER_SHADERHANDLE_INVALID &&
                s_hdMatPipeline.shaders[ShaderStage::ShaderStage_FragmentShader] != 0)
            {
                glDeleteShader(s_hdMatPipeline.shaders[ShaderStage::ShaderStage_FragmentShader]);
            }
            if (s_neutralNormal2D != 0)
            {
                glDeleteTextures(1, &s_neutralNormal2D);
            }
            if (s_neutralEmissive2D != 0)
            {
                glDeleteTextures(1, &s_neutralEmissive2D);
            }
        }
        s_hdMatReady = false;
        s_hdMatFailed = false;
        s_hdMatPipeline = ShaderPipeline{};
        s_neutralNormal2D = 0;
        s_neutralEmissive2D = 0;
    }
    if (g_renderCmdList != nullptr)
    {
        RenderState &st = g_renderCmdList->state;
        st.currentProgram = RENDER_SHADERPROGRAM_INVALID;
        st.modelMatrixCached = false;
        st.uniformCache = RenderStateUniformCache{};
        st.texture.texture = RENDER_TEXTUREHANDLE_INVALID;
        st.texture.type = TextureType::TextureType_Invalid;
        st.currentDrawMode = -1;
    }
}

void RenderState_SetPixelScale(float scale)
{
    if (g_renderCmdList != nullptr)
    {
        g_renderCmdList->state.pixelScale = hd2d_pixel_scale_clamp(scale);
    }
}

// Helper function to set up cached GL state before drawing
// Returns true if any state changed, false if all state was already set
bool RenderState_SetupCachedState(RenderState *state, const glm::mat4 &modelMatrix)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        (void)state;
        (void)modelMatrix;
        return false;
    }
#endif
    bool stateChanged = false;

    g_frameStats.drawCalls++;

    // the draw VAO/VBO pair is the only one bound on these targets at draw
    // time; guard with a cached value instead of re-issuing binds per draw
    // VAOs exist on desktop GL 3+ and ES 3 (has_vao); on them g_drawVAO is the
    // only bound pair at draw time - guard with a cached value instead of
    // re-issuing binds per draw. ES2/WebGL1 has no VAOs (has_vao false,
    // g_drawVAO never created)
    if (glctx_caps_get()->has_vao)
    {
        if (s_cachedVAO != g_drawVAO)
        {
            GL_CHECK(glBindVertexArray(g_drawVAO));
            s_cachedVAO = g_drawVAO;
        }
    }
    if (s_cachedVBO != g_drawVBO)
    {
        GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, g_drawVBO));
        s_cachedVBO = g_drawVBO;
    }

    const bool customPipeline = HasCustomShaderPipeline(state);
    const bool inSceneFbo =
        (state->framebuffer.handle != RENDER_FRAMEBUFFER_INVALID &&
         state->framebuffer.handle != 0);
    const bool wantHdMaterial =
        !customPipeline && HD2DPassHost_IsActive() && inSceneFbo &&
        (s_desiredMaterialParams[0] > 0.5f || s_desiredMaterialParams[1] > 0.5f) &&
        EnsureHDMaterialProgramReady();
    const uint32_t targetProg =
        customPipeline ? state->pipeline.program
                       : (wantHdMaterial ? s_hdMatPipeline.program : (uint32_t)_pProg);

    // bind shader program (always ensure it is active, but only when changed)
    if (state->currentProgram != targetProg)
    {
        GL_CHECK(glUseProgram(targetProg));
        state->currentProgram = targetProg;
        stateChanged = true;
    }

    if (wantHdMaterial)
    {
        // Upload full uniform set to the dedicated GL3 HD material shader (units 0..5).
        float targetSun[3] = { -1.0f, -1.0f, 0.5f };
        float targetRim[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        HD2DShadows_GetActiveDefaultUniforms(
            state->depth.enabled, inSceneFbo, targetSun, targetRim);

        float domDir[4] = { 0.0f, 0.0f, 1.0f, 0.0f };
        float domCol[4] = { 1.0f, 0.96f, 0.90f, 0.65f };
        HD2DLighting_GetDominantLightUniforms(domDir, domCol);

        if (s_hdMatProjLoc >= 0)
        {
            GL_CHECK(glUniformMatrix4fv(s_hdMatProjLoc, 1, false, state->projection));
        }
        if (s_hdMatModelLoc >= 0)
        {
            GL_CHECK(glUniformMatrix4fv(s_hdMatModelLoc, 1, false, glm::value_ptr(modelMatrix)));
        }
        if (s_hdMatAlphaEnLoc >= 0)
        {
            GL_CHECK(glUniform1i(s_hdMatAlphaEnLoc, state->alphaTest.enabled ? 1 : 0));
        }
        if (s_hdMatAlphaRefLoc >= 0)
        {
            GL_CHECK(glUniform1f(s_hdMatAlphaRefLoc, state->alphaTest.alphaRef));
        }
        if (s_hdMatDrawModeLoc >= 0)
        {
            GL_CHECK(glUniform1i(s_hdMatDrawModeLoc, state->currentDrawMode >= 0 ? state->currentDrawMode : 0));
        }
        if (s_hdMatColorsLoc >= 0)
        {
            GL_CHECK(glUniform1fv(s_hdMatColorsLoc, 96, state->currentColors));
        }
        if (s_hdMatViewportLoc >= 0)
        {
            GL_CHECK(glUniform2f(
                s_hdMatViewportLoc, state->viewportUniform[0], state->viewportUniform[1]));
        }
        if (s_hdMatCircleLoc >= 0)
        {
            GL_CHECK(glUniform3f(
                s_hdMatCircleLoc,
                state->circleTrans[0],
                state->circleTrans[1],
                state->circleTrans[2]));
        }
        if (s_hdMatSunLoc >= 0)
        {
            GL_CHECK(glUniform3f(s_hdMatSunLoc, targetSun[0], targetSun[1], targetSun[2]));
        }
        if (s_hdMatRimLoc >= 0)
        {
            GL_CHECK(glUniform4f(
                s_hdMatRimLoc, targetRim[0], targetRim[1], targetRim[2], targetRim[3]));
        }
        if (s_hdMatParamsLoc >= 0)
        {
            GL_CHECK(glUniform4f(
                s_hdMatParamsLoc,
                s_desiredMaterialParams[0],
                s_desiredMaterialParams[1],
                s_desiredMaterialParams[2],
                s_desiredMaterialParams[3]));
        }
        if (s_hdMatDomDirLoc >= 0)
        {
            GL_CHECK(glUniform4f(s_hdMatDomDirLoc, domDir[0], domDir[1], domDir[2], domDir[3]));
        }
        if (s_hdMatDomColLoc >= 0)
        {
            GL_CHECK(glUniform4f(s_hdMatDomColLoc, domCol[0], domCol[1], domCol[2], domCol[3]));
        }
        return stateChanged;
    }

    // Only upload default-shader (_pProg) uniforms when _pProg is bound;
    // issuing glUniform* with _pProg locations against a custom ShaderPipeline
    // raises GL_INVALID_OPERATION.
    if (!customPipeline)
    {
        // upload alpha test uniforms only when their tracked value changes
        if (s_cachedAlphaTestEnabled != (int)state->alphaTest.enabled)
        {
            GL_CHECK(glUniform1i(_uAlphaTestEnabled, state->alphaTest.enabled ? 1 : 0));
            s_cachedAlphaTestEnabled = state->alphaTest.enabled ? 1 : 0;
        }
        if (!f32eq(s_cachedAlphaRef, state->alphaTest.alphaRef))
        {
            GL_CHECK(glUniform1f(_uAlphaRef, state->alphaTest.alphaRef));
            s_cachedAlphaRef = state->alphaTest.alphaRef;
        }

        // Upload model matrix if changed
        if (!state->modelMatrixCached ||
            memcmp(state->cachedModelMatrix, &modelMatrix[0][0], sizeof(state->cachedModelMatrix)) != 0)
        {
            GL_CHECK(glUniformMatrix4fv(_uModel, 1, false, glm::value_ptr(modelMatrix)));
            memcpy(state->cachedModelMatrix, &modelMatrix[0][0], sizeof(state->cachedModelMatrix));
            state->modelMatrixCached = true;
            stateChanged = true;
        }

        // Sync dynamic time-of-day terrain sun vector & Pass 1c ambient rim-lighting
        // (Classic mode reverts verbatim to (-1, -1, 0.5) and rim alpha = 0).
        if (_uSunDir >= 0 || _uRimLight >= 0)
        {
            float targetSun[3] = { -1.0f, -1.0f, 0.5f };
            float targetRim[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            HD2DShadows_GetActiveDefaultUniforms(
                state->depth.enabled, inSceneFbo, targetSun, targetRim);

            if (_uSunDir >= 0 &&
                (!s_cachedSunValid || !f32eq(s_cachedSunDir[0], targetSun[0]) ||
                 !f32eq(s_cachedSunDir[1], targetSun[1]) ||
                 !f32eq(s_cachedSunDir[2], targetSun[2])))
            {
                GL_CHECK(glUniform3f(_uSunDir, targetSun[0], targetSun[1], targetSun[2]));
                s_cachedSunDir[0] = targetSun[0];
                s_cachedSunDir[1] = targetSun[1];
                s_cachedSunDir[2] = targetSun[2];
                s_cachedSunValid = true;
            }

            if (_uRimLight >= 0 &&
                (!s_cachedRimValid || !f32eq(s_cachedRimLight[0], targetRim[0]) ||
                 !f32eq(s_cachedRimLight[1], targetRim[1]) ||
                 !f32eq(s_cachedRimLight[2], targetRim[2]) ||
                 !f32eq(s_cachedRimLight[3], targetRim[3])))
            {
                GL_CHECK(glUniform4f(
                    _uRimLight, targetRim[0], targetRim[1], targetRim[2], targetRim[3]));
                s_cachedRimLight[0] = targetRim[0];
                s_cachedRimLight[1] = targetRim[1];
                s_cachedRimLight[2] = targetRim[2];
                s_cachedRimLight[3] = targetRim[3];
                s_cachedRimValid = true;
            }
        }
    }
    return stateChanged;
}

// Helper function to reset all render states to defaults after a draw call
void RenderState_ResetAllStates(RenderState *state)
{
    if (g_rendererDebugForceStateReset)
    {
        // Reset blend state
        //RenderState_SetBlendEnabled(state, false);
        //state->currentDrawMode = 1;
/*
        // Reset color to white
        RenderState_SetColor(state, g_ColorWhite);

        // Reset alpha test to default
        RenderState_SetAlphaTest(state, true, AlphaTestFunc::AlphaTestFunc_Greater, 0.f);

        // Reset stencil state
        RenderState_SetStencilEnabled(state, false);

        // Reset depth state
        RenderState_SetDepthEnabled(state, flase);

        // Reset scissor state
        RenderState_SetScissor(state, false, 0, 0, 0, 0);

        // Reset color mask
        RenderState_SetColorMask(state, ColorMask::ColorMask_All);

        // Reset shader pipeline
        RenderState_DisableShaderPipeline(state);

        // Reset GL program
        //GL_CHECK(glUseProgram(0));

        // Reset texture to default
        RenderState_SetTexture(state, TextureType::TextureType_Texture2D, RENDER_TEXTUREHANDLE_INVALID);

        // Reset framebuffer to default
        RenderState_SetFrameBuffer(state, {});

        // Reset uniform cache
        state->uniformCache = RenderStateUniformCache{};

        memset(state->currentColors, 0, sizeof(state->currentColors));
        state->currentProgram = 0;
        state->modelMatrixCached = false;
        */
    }
}

bool RenderState_FlushState(RenderState *state)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        (void)state;
        return true;
    }
#endif
    ScopedPerfMarker(__FUNCTION__);
    const TextureType flushTexType =
        (state->texture.type == TextureType::TextureType_Invalid)
            ? TextureType::TextureType_Texture2D
            : state->texture.type;
    RenderState_SetTexture(state, flushTexType, state->texture.texture, true);
    RenderState_SetFrameBuffer(state, state->framebuffer, true);
    RenderState_SetBlend(
        state,
        state->blend.enabled,
        state->blend.src,
        state->blend.dst,
        state->blend.equation,
        true);
    RenderState_SetAlphaTest(
        state, state->alphaTest.enabled, state->alphaTest.func, state->alphaTest.alphaRef, true);
    RenderState_SetStencil(
        state,
        state->stencil.enabled,
        state->stencil.func,
        state->stencil.ref,
        state->stencil.mask,
        state->stencil.stencilFail,
        state->stencil.depthFail,
        state->stencil.bothFail,
        true);
    RenderState_SetDepth(state, state->depth.enabled, state->depth.func, true);
    RenderState_SetColorMask(state, state->colorMask, true);
    RenderState_SetColor(state, state->color, true);
    RenderState_SetClearColor(state, state->clearColor, true);
    RenderState_SetScissor(
        state,
        state->scissor.enabled,
        state->scissor.x,
        state->scissor.y,
        state->scissor.width,
        state->scissor.height,
        true);

    glm::mat4 identity(1.0f);
    GL_CHECK(glUseProgram(_pProg));
    state->currentProgram = (uint32_t)_pProg;
    GL_CHECK(glUniformMatrix4fv(_uModel, 1, false, glm::value_ptr(identity)));
    memcpy(state->cachedModelMatrix, glm::value_ptr(identity), sizeof(state->cachedModelMatrix));
    state->modelMatrixCached = true;
    s_cachedAlphaTestEnabled = -1;
    s_cachedAlphaRef = -1.0f;
    s_cachedSunValid = false;
    s_cachedRimValid = false;
    s_desiredMaterialParams[0] = 0.0f;
    s_desiredMaterialParams[1] = 0.0f;
    s_desiredMaterialParams[2] = 0.0f;
    s_desiredMaterialParams[3] = 0.0f;
    state->currentDrawMode = 0;
    GL_CHECK(glUniform1i(_uDrawMode, 0));

    if (HasCustomShaderPipeline(state))
    {
        RenderState_SetShaderPipeline(state, &state->pipeline, true);
    }
    // FIXME uniform cache is not applied during flush, not sure if it should be applied or if the behavior
    // should be clear
    // TODO add a compile-time assert to ensure any newly added command is applied or properly ignored here

    return true;
}

bool RenderState_SetAlphaTest(
    RenderState *state, bool enabled, AlphaTestFunc func, float ref, bool forced)
{
    static GLenum s_alphaTestfuncToOGLFunc[] = {
        GL_NEVER,    // AlphaTest_NeverPass
        GL_ALWAYS,   // AlphaTest_AlwaysPass
        GL_EQUAL,    // AlphaTest_Equal
        GL_NOTEQUAL, // AlphaTest_Different
        GL_LESS,     // AlphaTest_Less
        GL_LEQUAL,   // AlphaTest_LessOrEqual
        GL_GREATER,  // AlphaTest_Greater
        GL_GEQUAL,   // AlphaTest_GreaterOrEqual
    };

    static_assert(
        countof(s_alphaTestfuncToOGLFunc) == AlphaTestFunc::AlphaTestFunc_Count,
        "missing alpha test funcs");

    bool changed = false;
    if (state->alphaTest.enabled != enabled || forced)
    {
        changed = true;
        state->alphaTest.enabled = enabled;
        // For GL3/GLES, we'll set the uniform when the program is used
        // Just store the state for now
    }

    auto differentFuncOrRef = [&]() -> bool {
        return state->alphaTest.func != func || !f32eq(state->alphaTest.alphaRef, ref);
    };

    if (enabled &&
        (differentFuncOrRef() || (forced && func != AlphaTestFunc::AlphaTestFunc_Invalid)))
    {
        changed = true;
        state->alphaTest.func = func;
        state->alphaTest.alphaRef = ref;
        // For GL3/GLES, we'll set the uniform when the program is used
        // Just store the state for now
    }

    return changed;
}

bool RenderState_SetBlend(
    RenderState *state,
    bool enabled,
    BlendFactor src,
    BlendFactor dst,
    BlendEquation equation,
    bool forced)
{
    static GLenum s_blendFactorToOGLEnum[] = {
        GL_ZERO,                // Zero
        GL_ONE,                 // One
        GL_ONE_MINUS_SRC_ALPHA, // OneMinusSrcAlpha
        GL_ONE_MINUS_SRC_COLOR, // OneMinusSrcColor
        GL_SRC_COLOR,           // SrcColor
        GL_SRC_ALPHA,           // SrcAlpha
        GL_DST_COLOR,           // DstColor
    };

    static GLenum s_blendEquationToOGLEnum[] = {
        GL_FUNC_ADD,              // Add
        GL_FUNC_REVERSE_SUBTRACT, // ReverseSubtract
    };

    static_assert(
        countof(s_blendFactorToOGLEnum) == BlendFactor::BlendFactor_Count,
        "missing blend factor mapping");
    static_assert(
        countof(s_blendEquationToOGLEnum) == BlendEquation::BlendEquation_Count,
        "missing blend equation mapping");

    bool changed = false;
    if (forced || state->blend.enabled != enabled || state->blend.src != src || state->blend.dst != dst || state->blend.equation != equation)
    {
        changed = true;
        state->blend.enabled = enabled;
#if defined(XUO_SDL_GPU)
        if (Render_IsGPUBackend())
        {
            if (enabled)
            {
                state->blend.src = src;
                state->blend.dst = dst;
                state->blend.equation = equation;
            }
            return true;
        }
#endif
        if (enabled)
        {
            GL_CHECK(glEnable(GL_BLEND));
            state->blend.src = src;
            state->blend.dst = dst;
            GL_CHECK(glBlendFunc(s_blendFactorToOGLEnum[src], s_blendFactorToOGLEnum[dst]));
            state->blend.equation = equation;
            GL_CHECK(glBlendEquation(s_blendEquationToOGLEnum[equation]));
        }
        else
        {
            GL_CHECK(glDisable(GL_BLEND));
        }
    }

    return changed;
}

bool RenderState_SetBlendEnabled(RenderState *state, bool enabled, bool forced)
{
    if (forced || state->blend.enabled != enabled)
    {
        RENDER_STATE_LOG_BLEND(state->blend.enabled, enabled);
        if (!forced)
        {
            RenderDebug_LogStackTrace("  BLEND STATE CHANGE");
        }
        state->blend.enabled = enabled;
#if defined(XUO_SDL_GPU)
        if (Render_IsGPUBackend())
        {
            return true;
        }
#endif
        if (enabled)
        {
            GL_CHECK(glEnable(GL_BLEND));
        }
        else
        {
            GL_CHECK(glDisable(GL_BLEND));
        }
        return true;
    }
    return false;
}

bool RenderState_SetDepth(RenderState *state, bool enabled, DepthFunc func, bool forced)
{
    static GLenum s_depthFuncToOGLFunc[] = {
        GL_NEVER,    // DepthFunc::DepthFunc_NeverPass,
        GL_ALWAYS,   // DepthFunc::DepthFunc_AlwaysPass,
        GL_EQUAL,    // DepthFunc::DepthFunc_Equal,
        GL_NOTEQUAL, // DepthFunc::DepthFunc_Different,
        GL_LESS,     // DepthFunc::DepthFunc_Less,
        GL_LEQUAL,   // DepthFunc::DepthFunc_LessOrEqual,
        GL_GREATER,  // DepthFunc::DepthFunc_Greater,
        GL_GEQUAL,   // DepthFunc::DepthFunc_GreaterOrEqual
    };

    static_assert(
        countof(s_depthFuncToOGLFunc) == DepthFunc::DepthFunc_Count, "missing depth func");

    if (forced || state->depth.enabled != enabled || (enabled && state->depth.func != func))
    {
        state->depth.enabled = enabled;
        state->depth.func = func;
#if defined(XUO_SDL_GPU)
        if (Render_IsGPUBackend())
        {
            if (!enabled)
            {
                HD2DShadows_SetPass1cRimActive(false);
            }
            return true;
        }
#endif
        if (enabled)
        {
            GL_CHECK(glEnable(GL_DEPTH_TEST));
            GL_CHECK(glDepthFunc(s_depthFuncToOGLFunc[func]));
        }
        else
        {
            GL_CHECK(glDisable(GL_DEPTH_TEST));
            HD2DShadows_SetPass1cRimActive(false);
        }
        return true;
    }

    return false;
}

bool RenderState_SetDepthEnabled(RenderState *state, bool enabled, bool forced)
{
    if (forced || state->depth.enabled != enabled)
    {
        state->depth.enabled = enabled;
#if defined(XUO_SDL_GPU)
        if (Render_IsGPUBackend())
        {
            if (!enabled)
            {
                HD2DShadows_SetPass1cRimActive(false);
            }
            return true;
        }
#endif
        if (enabled)
        {
            GL_CHECK(glEnable(GL_DEPTH_TEST));
        }
        else
        {
            GL_CHECK(glDisable(GL_DEPTH_TEST));
            HD2DShadows_SetPass1cRimActive(false);
        }
        return true;
    }

    return false;
}

bool RenderState_SetStencilEnabled(RenderState *state, bool enabled, bool forced)
{
    if (forced || state->stencil.enabled != enabled)
    {
        state->stencil.enabled = enabled;
#if defined(XUO_SDL_GPU)
        if (Render_IsGPUBackend())
        {
            return true;
        }
#endif
        if (enabled)
        {
            GL_CHECK(glEnable(GL_STENCIL_TEST));
        }
        else
        {
            GL_CHECK(glDisable(GL_STENCIL_TEST));
        }

        return true;
    }

    return false;
}

bool RenderState_SetStencil(
    RenderState *state,
    bool enabled,
    StencilFunc func,
    uint32_t ref,
    uint32_t mask,
    StencilOp stencilFail,
    StencilOp depthFail,
    StencilOp bothFail,
    bool forced)
{
    static GLenum s_stencilFuncToOGLFunc[] = {
        GL_NEVER,   // StencilFunc::StencilFunc_NeverPass
        GL_ALWAYS,  // StencilFunc::StencilFunc_AlwaysPass
        GL_LESS,    // StencilFunc::StencilFunc_Less
        GL_LEQUAL,  // StencilFunc::StencilFunc_LessOrEqual
        GL_GREATER, // StencilFunc::StencilFunc_Greater
        GL_GEQUAL,  // StencilFunc::StencilFunc_GreaterOrEqual
        GL_EQUAL,   // StencilFunc::StencilFunc_Equal
        GL_NOTEQUAL // StencilFunc::StencilFunc_Different
    };

    static GLenum s_stencilOpToOGLOp[] = {
        GL_KEEP,      // StencilOp::StencilOp_Keep
        GL_ZERO,      // StencilOp::StencilOp_Zero
        GL_REPLACE,   // StencilOp::StencilOp_Replace
        GL_INCR,      // StencilOp::StencilOp_IncrementClamp
        GL_INCR_WRAP, // StencilOp::StencilOp_IncrementWrap
        GL_DECR,      // StencilOp::StencilOp_DecrementClamp,
        GL_DECR_WRAP, // StencilOp::StencilOp_DecrementWrap,
        GL_INVERT     // StencilOp::StencilOp_Invert
    };

    static_assert(
        countof(s_stencilFuncToOGLFunc) == StencilFunc::StencilFunc_Count, "missing stencil func");
    static_assert(countof(s_stencilOpToOGLOp) == StencilOp::StencilOp_Count, "missing stencil op");

    if (forced || state->stencil.enabled != enabled ||
        (enabled && (state->stencil.func != func || state->stencil.stencilFail != stencilFail ||
                     state->stencil.depthFail != depthFail || state->stencil.bothFail != bothFail ||
                     state->stencil.ref != ref || state->stencil.mask != mask)))
    {
        state->stencil.enabled = enabled;
        state->stencil.func = func;
        state->stencil.stencilFail = stencilFail;
        state->stencil.depthFail = depthFail;
        state->stencil.bothFail = bothFail;
        state->stencil.ref = ref;
        state->stencil.mask = mask;
#if defined(XUO_SDL_GPU)
        if (Render_IsGPUBackend())
        {
            return true;
        }
#endif
        if (enabled)
        {
            GL_CHECK(glEnable(GL_STENCIL_TEST));
            GL_CHECK(glStencilFunc(s_stencilFuncToOGLFunc[func], ref, mask));
            GL_CHECK(glStencilOp(
                s_stencilOpToOGLOp[stencilFail],
                s_stencilOpToOGLOp[depthFail],
                s_stencilOpToOGLOp[bothFail]));
        }
        else
        {
            GL_CHECK(glDisable(GL_STENCIL_TEST));
        }
        return true;
    }

    return false;
}

bool RenderState_SetColorMask(RenderState *state, ColorMask mask, bool forced)
{
    if (forced || state->colorMask != mask)
    {
        state->colorMask = mask;
#if defined(XUO_SDL_GPU)
        if (Render_IsGPUBackend())
        {
            return true;
        }
#endif
        GL_CHECK(glColorMask(
            mask & ColorMask::ColorMask_Red ? GL_TRUE : GL_FALSE,
            mask & ColorMask::ColorMask_Green ? GL_TRUE : GL_FALSE,
            mask & ColorMask::ColorMask_Blue ? GL_TRUE : GL_FALSE,
            mask & ColorMask::ColorMask_Alpha ? GL_TRUE : GL_FALSE));
        return true;
    }

    return false;
}

bool RenderState_SetDrawMode(RenderState *state, int drawMode, bool forced)
{
    if (forced || state->currentDrawMode != drawMode)
    {
        state->currentDrawMode = drawMode;
#if defined(XUO_SDL_GPU)
        if (Render_IsGPUBackend())
        {
            return true;
        }
#endif
        if (!HasCustomShaderPipeline(state))
        {
            if (state->currentProgram != (uint32_t)_pProg)
            {
                GL_CHECK(glUseProgram(_pProg));
                state->currentProgram = (uint32_t)_pProg;
            }
            GL_CHECK(glUniform1i(_uDrawMode, drawMode));
        }
        return true;
    }

    return false;
}

bool RenderState_SetColor(RenderState *state, float4 color, bool forced)
{
    if (forced || state->color != color)
    {
        state->color = color;
        memcpy(state->color.rgba, color.rgba, sizeof(state->color.rgba));
        return true;
    }

    return false;
}

bool RenderState_SetClearColor(RenderState *state, float4 color, bool forced)
{
    if (forced || state->clearColor != color)
    {
        state->clearColor = color;
        memcpy(state->clearColor.rgba, color.rgba, sizeof(state->clearColor.rgba));
#if defined(XUO_SDL_GPU)
        if (Render_IsGPUBackend())
        {
            return true;
        }
#endif
        GL_CHECK(glClearColor(color[0], color[1], color[2], color[3]));
        return true;
    }

    return false;
}

bool RenderState_SetCircleTrans(
    RenderState *state, float x, float y, float radius, bool forced)
{
    const float scale = (state->viewport.scale != 0.0f) ? state->viewport.scale : 1.0f;
    const float ps = hd2d_pixel_scale_clamp(state->pixelScale);
    // convert the game-coordinate center to active-target viewport space (y-up from the
    // viewport origin): physical pixels on Retina swapchain, logical pixels inside
    // logical-art offscreen FBOs so gl_FragCoord.xy - uViewport aligns pixel-accurately.
    const float vx = (x - state->viewport.left) * scale * ps;
    const float vy = (state->viewport.sceneHeight - (y - state->viewport.top)) * scale * ps;
    const float vr = radius * ps;
    if (forced || !f32eq(state->circleTrans[0], vx) || !f32eq(state->circleTrans[1], vy) ||
        !f32eq(state->circleTrans[2], vr))
    {
        state->circleTrans[0] = vx;
        state->circleTrans[1] = vy;
        state->circleTrans[2] = vr;
#if defined(XUO_SDL_GPU)
        if (Render_IsGPUBackend())
        {
            return true;
        }
#endif
        if (!HasCustomShaderPipeline(state))
        {
            if (state->currentProgram != (uint32_t)_pProg)
            {
                GL_CHECK(glUseProgram(_pProg));
                state->currentProgram = (uint32_t)_pProg;
            }
            GL_CHECK(glUniform3f(_uCircleTrans, vx, vy, vr));
        }
        return true;
    }
    return false;
}

bool RenderState_SetViewport(RenderState *state, float x, float y, bool forced)
{
    if (forced || !f32eq(state->viewportUniform[0], x) || !f32eq(state->viewportUniform[1], y))
    {
        state->viewportUniform[0] = x;
        state->viewportUniform[1] = y;
#if defined(XUO_SDL_GPU)
        if (Render_IsGPUBackend())
        {
            return true;
        }
#endif
        if (!HasCustomShaderPipeline(state))
        {
            if (state->currentProgram != (uint32_t)_pProg)
            {
                GL_CHECK(glUseProgram(_pProg));
                state->currentProgram = (uint32_t)_pProg;
            }
            GL_CHECK(glUniform2f(_uViewport, x, y));
        }
        return true;
    }
    return false;
}

bool RenderState_SetColorPalette(RenderState *state, const float *colors, bool forced)
{
    constexpr int paletteSize = 96;
    assert(sizeof(state->currentColors) == paletteSize * sizeof(float));
    if (forced || memcmp(state->currentColors, colors, paletteSize * sizeof(float)) != 0)
    {
        memcpy(state->currentColors, colors, paletteSize * sizeof(float));
#if defined(XUO_SDL_GPU)
        if (Render_IsGPUBackend())
        {
            state->paletteVersion++;
            return true;
        }
#endif
        if (!HasCustomShaderPipeline(state))
        {
            if (state->currentProgram != (uint32_t)_pProg)
            {
                GL_CHECK(glUseProgram(_pProg));
                state->currentProgram = (uint32_t)_pProg;
            }
            GL_CHECK(glUniform1fv(_uColors, paletteSize, colors));
        }
        state->paletteVersion++;
        return true;
    }

    return false;
}

bool RenderState_SetShaderUniform(
    RenderState *state, uint32_t id, const void *value, ShaderUniformType type, bool forced)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        (void)state;
        (void)id;
        (void)value;
        (void)type;
        (void)forced;
        return false;
    }
#endif
    if (state->pipeline.program == RENDER_SHADERPROGRAM_INVALID || state->pipeline.program == 0)
    {
        return false;
    }

    assert(id < state->pipeline.uniformCount);
    if (id >= state->pipeline.uniformCount)
    {
        return false;
    }

    const uint32_t location = state->pipeline.uniforms[id].location;
    if (location == RENDER_SHADERUNIFORMLOC_INVALID)
    {
        return false;
    }

    const uint32_t uniformSize = Render_ShaderUniformTypeToSize(type);

    if (forced || (!state->uniformCache.dataSet[id] ||
                   memcmp(state->uniformCache.data[id], value, uniformSize) != 0))
    {
        if (state->currentProgram != state->pipeline.program)
        {
            GL_CHECK(glUseProgram(state->pipeline.program));
            state->currentProgram = state->pipeline.program;
        }

        switch (type)
        {
            case ShaderUniformType::ShaderUniformType_Int1:
            {
                const auto typedValue = *(const GLint *)value;
                GL_CHECK(glUniform1i((GLint)location, typedValue));
                break;
            }

            case ShaderUniformType::ShaderUniformType_Float1:
            {
                const auto typedValue = *(const GLfloat *)value;
                GL_CHECK(glUniform1f((GLint)location, typedValue));
                break;
            }

            case ShaderUniformType::ShaderUniformType_Float2:
            {
                const auto *typedValue = (const GLfloat *)value;
                GL_CHECK(glUniform2f((GLint)location, typedValue[0], typedValue[1]));
                break;
            }

            case ShaderUniformType::ShaderUniformType_Float3:
            {
                const auto *typedValue = (const GLfloat *)value;
                GL_CHECK(glUniform3f((GLint)location, typedValue[0], typedValue[1], typedValue[2]));
                break;
            }

            case ShaderUniformType::ShaderUniformType_Float4:
            {
                const auto *typedValue = (const GLfloat *)value;
                GL_CHECK(glUniform4f(
                    (GLint)location, typedValue[0], typedValue[1], typedValue[2], typedValue[3]));
                break;
            }

            case ShaderUniformType::ShaderUniformType_Mat4:
            {
                const auto *typedValue = (const GLfloat *)value;
                GL_CHECK(glUniformMatrix4fv((GLint)location, 1, GL_FALSE, typedValue));
                break;
            }

            // Large uniform types
            case ShaderUniformType::ShaderUniformType_Float1V:
            default:
            {
                assert(false);
                return false;
            }
        }

        assert(uniformSize <= RENDERSTATE_SHADER_UNIFORMDATA_SIZE);
        if (uniformSize <= RENDERSTATE_SHADER_UNIFORMDATA_SIZE)
        {
            memcpy(state->uniformCache.data[id], value, uniformSize);
            state->uniformCache.dataSet[id] = true;
        }

        return true;
    }

    return false;
}

bool RenderState_SetShaderLargeUniform(
    RenderState *state,
    uint32_t id,
    void *value,
    uint32_t count,
    ShaderUniformType type,
    bool forced)
{
    (void)forced;
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        (void)state;
        (void)id;
        (void)value;
        (void)count;
        (void)type;
        return false;
    }
#endif
    if (state->pipeline.program == RENDER_SHADERPROGRAM_INVALID || state->pipeline.program == 0)
    {
        return false;
    }

    assert(id < state->pipeline.uniformCount);
    if (id >= state->pipeline.uniformCount)
    {
        return false;
    }

    const uint32_t location = state->pipeline.uniforms[id].location;
    if (location == RENDER_SHADERUNIFORMLOC_INVALID)
    {
        return false;
    }

    if (state->currentProgram != state->pipeline.program)
    {
        GL_CHECK(glUseProgram(state->pipeline.program));
        state->currentProgram = state->pipeline.program;
    }

    switch (type)
    {
        case ShaderUniformType::ShaderUniformType_Float1V:
        {
            auto *typedValue = (GLfloat *)value;
            GL_CHECK(glUniform1fv((GLint)location, count, typedValue));
            break;
        }

        default:
        {
            assert(false);
            return false;
        }
    }

    return true;
}

bool RenderState_SetShaderPipeline(RenderState *state, ShaderPipeline *pipeline, bool forced)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        (void)state;
        (void)pipeline;
        (void)forced;
        return false;
    }
#endif
    if (pipeline == nullptr || pipeline->program == RENDER_SHADERPROGRAM_INVALID ||
        pipeline->program == 0)
    {
        return RenderState_DisableShaderPipeline(state, forced);
    }

    if (state->pipeline.program != pipeline->program ||
        state->currentProgram != pipeline->program || forced)
    {
        GL_CHECK(glUseProgram(pipeline->program));
        if (&state->pipeline != pipeline)
        {
            memcpy(&state->pipeline, pipeline, sizeof(*pipeline));
        }
        state->currentProgram = pipeline->program;
        state->uniformCache = RenderStateUniformCache{};

        return true;
    }

    return false;
}

bool RenderState_DisableShaderPipeline(RenderState *state, bool forced)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        (void)forced;
        state->pipeline = ShaderPipeline{};
        state->uniformCache = RenderStateUniformCache{};
        return false;
    }
#endif
    if (state->pipeline.program != RENDER_SHADERPROGRAM_INVALID || forced)
    {
        state->pipeline = ShaderPipeline{};
        state->uniformCache = RenderStateUniformCache{};
        if (_pProg != 0)
        {
            GL_CHECK(glUseProgram(_pProg));
            state->currentProgram = (uint32_t)_pProg;
            // Re-sync default-shader uniforms that may have changed while the
            // custom ShaderPipeline was bound.
            GL_CHECK(glUniformMatrix4fv(_uProjectionView, 1, false, state->projection));
            GL_CHECK(glUniform2f(_uViewport, state->viewportUniform[0], state->viewportUniform[1]));
            GL_CHECK(glUniform3f(
                _uCircleTrans,
                state->circleTrans[0],
                state->circleTrans[1],
                state->circleTrans[2]));
            if (state->currentDrawMode >= 0)
            {
                GL_CHECK(glUniform1i(_uDrawMode, state->currentDrawMode));
            }
            GL_CHECK(glUniform1fv(_uColors, 96, state->currentColors));
        }
        else
        {
            state->currentProgram = RENDER_SHADERPROGRAM_INVALID;
        }
        s_cachedAlphaTestEnabled = -1;
        s_cachedAlphaRef = -1.0f;
        s_cachedSunValid = false;
        s_cachedRimValid = false;
        state->modelMatrixCached = false;

        return true;
    }
    return false;
}

bool RenderState_SetMaterialArrays(
    RenderState *state,
    texture_handle_t albedoArray,
    texture_handle_t normalArray,
    texture_handle_t emissiveArray,
    bool forced)
{
    (void)state;
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        (void)albedoArray;
        (void)normalArray;
        (void)emissiveArray;
        (void)forced;
        return false;
    }
#endif
    if (!glctx_caps_get()->has_sampler_array)
    {
        return false;
    }

    const bool bindUnit1 = forced || (s_cachedArrayUnit1 != albedoArray);
    const bool bindUnit2 = forced || (s_cachedArrayUnit2 != normalArray);
    const bool bindUnit3 = forced || (s_cachedArrayUnit3 != emissiveArray);
    if (!bindUnit1 && !bindUnit2 && !bindUnit3)
    {
        return false;
    }

    if (bindUnit1)
    {
        GL_CHECK(glActiveTexture(GL_TEXTURE1));
        const GLuint glTex1 =
            (albedoArray != RENDER_TEXTUREHANDLE_INVALID && albedoArray != 0) ? albedoArray : 0u;
        if (glTex1 != 0u)
        {
            GLTextureTracker_OnBind("SetTexture(2DArray:Unit1)", glTex1);
        }
        GL_CHECK(glBindTexture(GL_TEXTURE_2D_ARRAY, glTex1));
        s_cachedArrayUnit1 = albedoArray;
        g_frameStats.textureBinds++;
    }

    if (bindUnit2)
    {
        GL_CHECK(glActiveTexture(GL_TEXTURE2));
        const GLuint glTex2 =
            (normalArray != RENDER_TEXTUREHANDLE_INVALID && normalArray != 0) ? normalArray : 0u;
        if (glTex2 != 0u)
        {
            GLTextureTracker_OnBind("SetTexture(2DArray:Unit2_N)", glTex2);
        }
        GL_CHECK(glBindTexture(GL_TEXTURE_2D_ARRAY, glTex2));
        s_cachedArrayUnit2 = normalArray;
        g_frameStats.textureBinds++;
    }

    if (bindUnit3)
    {
        GL_CHECK(glActiveTexture(GL_TEXTURE3));
        const GLuint glTex3 =
            (emissiveArray != RENDER_TEXTUREHANDLE_INVALID && emissiveArray != 0) ? emissiveArray
                                                                                  : 0u;
        if (glTex3 != 0u)
        {
            GLTextureTracker_OnBind("SetTexture(2DArray:Unit3_E)", glTex3);
        }
        GL_CHECK(glBindTexture(GL_TEXTURE_2D_ARRAY, glTex3));
        s_cachedArrayUnit3 = emissiveArray;
        g_frameStats.textureBinds++;
    }

    GL_CHECK(glActiveTexture(GL_TEXTURE0));
    return true;
}

void RenderState_NotifyMaterial2DDestroyed(texture_handle_t tex)
{
    if (tex == RENDER_TEXTUREHANDLE_INVALID || tex == 0u)
    {
        return;
    }
    if (s_cached2DUnit4 == tex)
    {
        s_cached2DUnit4 = RENDER_TEXTUREHANDLE_INVALID;
    }
    if (s_cached2DUnit5 == tex)
    {
        s_cached2DUnit5 = RENDER_TEXTUREHANDLE_INVALID;
    }
}

void RenderState_SetMaterialState(
    RenderState *state,
    TextureType textureType,
    texture_handle_t normalTex,
    texture_handle_t emissiveTex,
    uint8_t materialFlags,
    bool forced)
{
    (void)state;
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        (void)textureType;
        (void)normalTex;
        (void)emissiveTex;
        (void)materialFlags;
        (void)forced;
        return;
    }
#endif
    const bool isArray = (textureType == TextureType::TextureType_Texture2DArray);
    const bool hasNormal =
        ((materialFlags & RenderMaterial_HasNormal) != 0u) &&
        normalTex != RENDER_TEXTUREHANDLE_INVALID && normalTex != 0u;
    const bool hasEmissive =
        ((materialFlags & RenderMaterial_HasEmissive) != 0u) &&
        emissiveTex != RENDER_TEXTUREHANDLE_INVALID && emissiveTex != 0u;
    const bool isDxt5nm = hasNormal && ((materialFlags & RenderMaterial_NormalDXT5nm) != 0u);

    s_desiredMaterialParams[0] = hasNormal ? 1.0f : 0.0f;
    s_desiredMaterialParams[1] = hasEmissive ? 1.0f : 0.0f;
    s_desiredMaterialParams[2] = isDxt5nm ? 1.0f : 0.0f;
    s_desiredMaterialParams[3] = (!isArray && (hasNormal || hasEmissive)) ? 1.0f : 0.0f;

    if (!isArray && (hasNormal || hasEmissive))
    {
        EnsureNeutralMaterial2DTextures();
        const texture_handle_t targetUnit4 = hasNormal ? normalTex : s_neutralNormal2D;
        const texture_handle_t targetUnit5 = hasEmissive ? emissiveTex : s_neutralEmissive2D;
        const bool bind4 = forced || (s_cached2DUnit4 != targetUnit4);
        const bool bind5 = forced || (s_cached2DUnit5 != targetUnit5);
        if (bind4 || bind5)
        {
            if (bind4)
            {
                GL_CHECK(glActiveTexture(GL_TEXTURE4));
                GLTextureTracker_OnBind("SetTexture(2D:Unit4_N)", targetUnit4);
                GL_CHECK(glBindTexture(GL_TEXTURE_2D, targetUnit4));
                s_cached2DUnit4 = targetUnit4;
                g_frameStats.textureBinds++;
            }
            if (bind5)
            {
                GL_CHECK(glActiveTexture(GL_TEXTURE5));
                GLTextureTracker_OnBind("SetTexture(2D:Unit5_E)", targetUnit5);
                GL_CHECK(glBindTexture(GL_TEXTURE_2D, targetUnit5));
                s_cached2DUnit5 = targetUnit5;
                g_frameStats.textureBinds++;
            }
            GL_CHECK(glActiveTexture(GL_TEXTURE0));
        }
    }
}

bool RenderState_SetTexture(
    RenderState *state, TextureType type, texture_handle_t texture, bool forced)
{
    if (type == TextureType::TextureType_Invalid && texture == RENDER_TEXTUREHANDLE_INVALID)
    {
        type = TextureType::TextureType_Texture2D;
    }

    // ADR-003 / MOD-031: Unit-1 GL_TEXTURE_2D_ARRAY switching (+ paired Unit-2 _n & Unit-3 _e)
    // kept orthogonal to Unit-0 sampler2D so array binds never clobber Unit-0 state cache.
    if (type == TextureType::TextureType_Texture2DArray)
    {
        texture_handle_t normalArr = RENDER_TEXTUREHANDLE_INVALID;
        texture_handle_t emissiveArr = RENDER_TEXTUREHANDLE_INVALID;
        Render_GetPairedMaterialArrays(texture, normalArr, emissiveArr);
        return RenderState_SetMaterialArrays(state, texture, normalArr, emissiveArr, forced);
    }

    auto textureTypeToOGLType = [](TextureType textureType) {
        switch (textureType)
        {
            case TextureType::TextureType_Texture2D:
            case TextureType::TextureType_Texture2D_Mipmapped:
            {
                return GL_TEXTURE_2D;
            }

            default:
            {
                assert(false);
                break;
            }
        }
        return 0;
    };

    if (state->texture.texture != texture || state->texture.type != type || forced)
    {
        state->texture.texture = texture;
        state->texture.type = type;
#if defined(XUO_SDL_GPU)
        if (Render_IsGPUBackend())
        {
            return true;
        }
#endif
        if (texture == RENDER_TEXTUREHANDLE_INVALID)
        {
#if defined(USE_GLES) || defined(USE_GL3)
            // Bind the missing-texture checkerboard
            GLTextureTracker_OnBind("SetTexture(default)", _defaultTex);
            GL_CHECK(glBindTexture(textureTypeToOGLType(type), _defaultTex));
#endif
        }
        else
        {
            GLTextureTracker_OnBind("SetTexture", texture);
            GL_CHECK(glBindTexture(textureTypeToOGLType(type), texture));
            if (type == TextureType::TextureType_Texture2D_Mipmapped)
            {
                GL_CHECK(glGenerateMipmap(GL_TEXTURE_2D));
            }
        }
        g_frameStats.textureBinds++;

        return true;
    }

    return false;
}

bool RenderState_SetFrameBuffer(RenderState *state, frame_buffer_t fb, bool forced)
{
    if (forced || (state->framebuffer.handle != fb.handle ||
                   state->framebuffer.texture != fb.texture ||
                   state->framebuffer.depthStencilRbo != fb.depthStencilRbo))
    {
#if defined(XUO_SDL_GPU)
        if (Render_IsGPUBackend())
        {
            if (fb.handle != RENDER_FRAMEBUFFER_INVALID && fb.handle != 0)
            {
                state->pixelScale = 1.0f;
            }
            else
            {
                HD2DShadows_SetPass1cRimActive(false);
                state->pixelScale = Render_GetDefaultPixelScale();
            }
            state->framebuffer = fb;
            return true;
        }
#endif
        if (fb.handle != RENDER_FRAMEBUFFER_INVALID && fb.handle != 0)
        {
            GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, fb.handle));
            // Offscreen logical-art FBOs render at 1x logical density by default;
            // Phase 4 physical-Retina FBOs may explicitly override via RenderState_SetPixelScale.
            state->pixelScale = 1.0f;
        }
        else
        {
            GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, 0));
            HD2DShadows_SetPass1cRimActive(false);
            state->pixelScale = Render_GetDefaultPixelScale();
        }
        state->framebuffer = fb;
        return true;
    }
    return false;
}

bool RenderState_SetViewParams(
    RenderState *state,
    int scene_x,
    int scene_y,
    int scene_width,
    int scene_height,
    int window_width,
    int window_height,
    int camera_nearZ,
    int camera_farZ,
    float scene_scale,
    bool proj_flipped_y,
    bool forced)
{
    const int right = scene_x + scene_width;
    const int needed_height = scene_y + scene_height;
    const int bottom = window_height - needed_height;
    if (state->framebuffer.handle == RENDER_FRAMEBUFFER_INVALID || state->framebuffer.handle == 0)
    {
        state->pixelScale = Render_GetDefaultPixelScale();
    }
    const float ps = hd2d_pixel_scale_clamp(state->pixelScale);

    if (forced ||
        state->viewport.left != scene_x ||
        state->viewport.right != right ||
        state->viewport.bottom != bottom ||
        state->viewport.top != scene_y ||
        state->viewport.nearZ != camera_nearZ ||
        state->viewport.farZ != camera_farZ ||
        !f32eq(state->viewport.scale, scene_scale) ||
        state->viewport.proj_flipped_y != proj_flipped_y ||
        !f32eq(state->appliedViewportPixelScale, ps))
    {
        ScopedPerfMarker(__FUNCTION__);

        state->viewport.left = scene_x;
        state->viewport.right = right;
        state->viewport.bottom = bottom;
        state->viewport.top = scene_y;
        state->viewport.nearZ = camera_nearZ;
        state->viewport.farZ = camera_farZ;
        state->viewport.scale = scene_scale;
        state->viewport.proj_flipped_y = proj_flipped_y;
        state->appliedViewportPixelScale = ps;

        const float scaledRight = right * scene_scale;
        const float scaledLeft = scene_x * scene_scale - (scaledRight - right);
        const float scaledBottom = (scene_y + scene_height) * scene_scale;
        const float scaledTop = scene_y * scene_scale - (scaledBottom - (scene_y + scene_height));

        int physVp[4] = { 0, 0, 0, 0 };
        hd2d_pixel_scale_rect(scene_x, bottom, scene_width, scene_height, ps, physVp);
#if defined(XUO_SDL_GPU)
        if (Render_IsGPUBackend())
        {
            (void)window_width;
            int gpuPhysVp[4] = { 0, 0, 0, 0 };
            hd2d_pixel_scale_rect(scene_x, scene_y, scene_width, scene_height, ps, gpuPhysVp);
            const auto projection = glm::orthoZO(
                scaledLeft,
                scaledRight,
                scaledBottom,
                scaledTop,
                float(camera_nearZ),
                float(camera_farZ));
            memcpy(state->projection, glm::value_ptr(projection), sizeof(state->projection));
            state->viewport.sceneHeight = scene_height;
            state->viewportUniform[0] = float(gpuPhysVp[0]);
            state->viewportUniform[1] = float(gpuPhysVp[1]);
            return true;
        }
#endif
        GL_CHECK(glViewport(physVp[0], physVp[1], physVp[2], physVp[3]));
        // TODO: gles - projection ortho view parms
        const auto projection = glm::ortho(
            scaledLeft,
            scaledRight,
            proj_flipped_y ? scaledTop : scaledBottom,
            proj_flipped_y ? scaledBottom : scaledTop,
            float(camera_nearZ),
            float(camera_farZ));
        memcpy(state->projection, glm::value_ptr(projection), sizeof(state->projection));

        // the checktrans shader needs the active-target viewport origin in physical
        // framebuffer pixels so gl_FragCoord.xy - uViewport matches uCircleTrans
        state->viewport.sceneHeight = scene_height;
        if (!HasCustomShaderPipeline(state))
        {
            if (state->currentProgram != (uint32_t)_pProg)
            {
                GL_CHECK(glUseProgram(_pProg));
                state->currentProgram = (uint32_t)_pProg;
            }
            GL_CHECK(glUniformMatrix4fv(_uProjectionView, 1, false, glm::value_ptr(projection)));
            RenderState_SetViewport(state, float(physVp[0]), float(physVp[1]), true);
        }
        else
        {
            state->viewportUniform[0] = float(physVp[0]);
            state->viewportUniform[1] = float(physVp[1]);
        }
        return true;
    }
    return false;
}

bool RenderState_SetModelViewTranslation(RenderState *state, float3 pos, bool forced)
{
    // Accumulate translation in state for GL3/GLES (like glTranslatef does)
    state->modelTranslation.rgb[0] += pos[0];
    state->modelTranslation.rgb[1] += pos[1];
    state->modelTranslation.rgb[2] += pos[2];
    return true;
}

bool RenderState_SetScissor(
    RenderState *state, bool enabled, int x, int y, uint32_t width, uint32_t height, bool forced)
{
    bool changed = false;
    if (forced || (state->scissor.enabled != enabled))
    {
        changed = true;
        state->scissor.enabled = enabled;
#if defined(XUO_SDL_GPU)
        if (!Render_IsGPUBackend())
#endif
        {
            if (enabled)
            {
                GL_CHECK(glEnable(GL_SCISSOR_TEST));
            }
            else
            {
                GL_CHECK(glDisable(GL_SCISSOR_TEST));
            }
        }
    }

    const float ps = hd2d_pixel_scale_clamp(state->pixelScale);
    if (forced || (state->scissor.x != x || state->scissor.y != y ||
                   state->scissor.width != width || state->scissor.height != height ||
                   !f32eq(state->appliedScissorPixelScale, ps)))
    {
        changed = true;
        state->scissor.x = x;
        state->scissor.y = y;
        state->scissor.width = width;
        state->scissor.height = height;
        state->appliedScissorPixelScale = ps;

#if defined(XUO_SDL_GPU)
        if (Render_IsGPUBackend())
        {
            return true;
        }
#endif

        // Callers pass game-window logical coordinates (origin top-left, Y down)
        // while glScissor takes active-target physical framebuffer coordinates
        // (origin bottom-left, Y up); scale the logical rect by pixelScale and flip
        // against the active GL viewport (which is already in physical pixels).
        int physScissor[4] = { 0, 0, 0, 0 };
        hd2d_pixel_scale_rect(x, y, (int)width, (int)height, ps, physScissor);
        GLint viewport[4] = { 0, 0, 0, 0 };
        GL_CHECK(glGetIntegerv(GL_VIEWPORT, viewport));
        const int gl_scissor_y = state->viewport.proj_flipped_y
                                     ? viewport[1] + physScissor[1]
                                     : viewport[1] + viewport[3] - physScissor[1] - physScissor[3];
        GL_CHECK(glScissor(
            physScissor[0], gl_scissor_y, (GLsizei)physScissor[2], (GLsizei)physScissor[3]));
    }
    return changed;
}
#endif // #if defined(USE_GL3) || defined(USE_GLES)
