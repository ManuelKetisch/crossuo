// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2020 Everton Fernando Patitucci da Silva

#include "../Renderer/RenderAPI.h"
#if defined(USE_GL3) || defined(USE_GLES)
#define RENDERER_INTERNAL
#include "../Renderer/RenderInternal.h"
#include "../Renderer/RenderBatch.h"
#include "../Renderer/RenderTexture.h"
#include "../Renderer/RenderFrameBuffer.h"
#include "../Renderer/HD2DShadows.h"
#include "../Renderer/HD2DPassHost.h"
#include "../Renderer/HD2DLighting.h"
#if defined(XUO_SDL_GPU)
#include "GPU/RenderGPUDevice.h"
#include "GPU/RenderGPUExecute.h"
#endif
#include <external/gfx/hd2d_upscale.h>
#include "Debug/RenderDebug.h"
#include "Debug/GLTextureTracker.h"
#include "../Utility/PerfMarker.h"
#include <assert.h>
#if defined(XUO_EMSC)
#include <emscripten/html5.h>

#endif
#include <string.h> // memcmp, memcpy
#include <stdlib.h> // malloc
#include <algorithm>
#include <vector>
#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/ext/matrix_clip_space.hpp>
#include "ShaderData.h"
#define countof(xarray) (sizeof(xarray) / sizeof(xarray[0]))

// clang-format off
// SDL_PIXELFORMAT_ABGR8888
static const uint32_t _missingTexture[] = {
    0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff,
    0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000,
    0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff,
    0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000,
    0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff,
    0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000,
    0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff,
    0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000, 0xffff00ff, 0x00000000,
};
static const uint32_t _whiteTexture[] = {
    0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
    0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
    0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
    0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
    0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
    0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
    0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
    0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
};
// clang-format on
extern uint32_t _vao;
extern uint32_t _vbo;
extern uint32_t _vio;
extern uint32_t _defaultTex;
extern uint32_t _whiteTex;
extern int _inPos;
extern int _inColor;
extern int _inUV;
extern int _inNormal;
extern int _uProjectionView;
extern int _uModel;
uint32_t _vao = 0;
uint32_t _vibuffers[2] = { 0, 0 };
uint32_t _defaultTex = 0;
uint32_t _whiteTex = 0;
int _inPos = 0;
int _inLayer = 0;
int _inColor = 0;
int _inUV = 0;
int _inNormal = 0;
int _uTexArray = 0;
int _uProjectionView = 0;
int _uModel = 0;
int _uTex = 0;
int _pProg = 0;


int _uAlphaTestEnabled = 0;
int _uAlphaRef = 0;
int _uDrawMode = 0;
int _uColors = 0;
int _uCircleTrans = 0;
int _uViewport = 0;
int _uSunDir = -1;
int _uRimLight = -1;

bool g_rendererDebugForceStateReset = false;

// Persistent vertex buffers for optimized rendering (avoid per-draw allocation)
uint32_t g_drawVAO = 0;
uint32_t g_drawVBO = 0;
size_t g_vboSize = 0;
size_t g_vboOffset = 0;
const size_t MAX_VERTICES = 65536; // Support up to 64k vertices



struct
{
    SDL_GLContext context = nullptr;
    SDL_Window *window = nullptr;
    // set when the GL context is gone; global/static destructors may still try
    // to release GL resources afterwards (destruction order at exit is not
    // guaranteed), and issuing GL calls on a dead context corrupts the driver
    // state and crashes the process
    bool shutdown = false;
} g_render;

float Render_GetDefaultPixelScale()
{
    if (g_render.window == nullptr)
    {
        return 1.0f;
    }
    if ((SDL_GetWindowFlags(g_render.window) & SDL_WINDOW_HIGH_PIXEL_DENSITY) == 0)
    {
        return 1.0f;
    }
    return hd2d_pixel_scale_clamp(SDL_GetWindowPixelDensity(g_render.window));
}



static void Render_HDArrayInitCaps();
static void Render_HDArrayOnEndFrame();

bool Render_Init(SDL_Window *window)
{
    // mark the renderer as down on ANY process exit path (atexit handlers run
    // in reverse order, so this executes before the global/static destructors),
    atexit([] { g_render.shutdown = true; });
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackendRequested())
    {
        if (!RenderGPUDevice_Init(window))
        {
            return false;
        }
        if (!RenderGPUExecute_Init())
        {
            RenderGPUDevice_Shutdown();
            return false;
        }
        g_render.window = window;
        g_render.context = nullptr;
        _defaultTex = RenderGPUDevice_GetDefaultTextureHandle();
        _whiteTex = RenderGPUDevice_GetWhiteTextureHandle();
        RenderState_SetPixelScale(Render_GetDefaultPixelScale());
        return true;
    }
#endif
#if defined(XUO_GL_RUNTIME)
    // glctx already created and destroyed a probe context of the chosen
    // flavour; recreate the real one with exactly those attributes
    glctx_apply_attributes(glctx_flavor_get(), true);
#else
    win_gfx_context_attrbutes(true);
#endif
    auto *context = SDL_GL_GetCurrentContext();
    if (context == nullptr && window != nullptr)
    {
        context = SDL_GL_CreateContext(window);
    }
    if (context == nullptr)
    {
        // CGameWindow creates a context up front with its own attributes; on a
        // backend where those do not match what the renderer needs (desktop
        // GLES lives on an EGL ES3 context) the stale one must go before a
        // differently configured context can be requested.
        SDL_GLContext stale = SDL_GL_GetCurrentContext();
        if (stale != nullptr)
        {
            SDL_GL_MakeCurrent(window, nullptr);
            SDL_GL_DestroyContext(stale);
        }
        Error(Renderer, "could not create the GL context: %s", SDL_GetError());
        return false;
    }
#if defined(XUO_EMSC)
    // the current context may be the browser's own webgl handle (no SDL
    // context involved): never hand it to SDL_GL_CreateContext
    if (context != nullptr && g_render.context == nullptr &&
        emscripten_webgl_get_current_context() > 0)
    {
        context = nullptr;
    }
#endif
    if (context != nullptr)
    {
        // always bind: the GL state (GL.currentContext) is only set on
        // MakeCurrent. On the web this also binds the WebGL2 context the
        // emscripten bootstrap already made current on the canvas, which SDL
        // returns as-is when the requested attributes match.
        SDL_GL_MakeCurrent(window, context);
    }
#if defined(XUO_EMSC)
    else
    {
        // browser-side GL setup over the canvas, for when SDL's emscripten GL
        // driver did not adopt the bootstrap context (attribute mismatch)
        EmscriptenWebGLContextAttributes attrs;
        emscripten_webgl_init_context_attributes(&attrs);
        attrs.majorVersion = 2; // WebGL2
        attrs.minorVersion = 0;
        attrs.stencil = 1;
        attrs.depth = 1;
        EMSCRIPTEN_WEBGL_CONTEXT_HANDLE wctx =
            emscripten_webgl_create_context("#canvas", &attrs);
        if (wctx <= 0)
        {
            Error(Renderer, "emscripten: could not create a WebGL2 context (%d)", (int)wctx);
            return false;
        }
        emscripten_webgl_make_context_current(wctx);
        context = (SDL_GLContext)(uintptr_t)wctx;
        g_render.context = context;
    }
#endif
#if defined(USE_GLES)
    // resolve the renderer entry points through SDL (see
    // gfx_gl_load_proc_address): this backend has no gl3w/glew, and on an
    // ES-only stack libGL's glX path does not exist either. Must run before
    // GLTextureTracker_Install wraps glGenTextures/glDeleteTextures.
    const int missing = gfx_gl_load_proc_address();
    if (missing != 0)
    {
        Warning(
            Renderer,
            "%d GL entry point(s) not resolvable on this driver: %s",
            missing,
            gfx_gl_missing_summary());
    }
#endif // defined(USE_GLES)

#if defined(USE_GLEW) && !defined(XUO_GLES_DESKTOP)
    int glewInitResult = glewInit();
    if (glewInitResult != 0)
    {
        SDL_GL_DestroyContext(SDL_GL_GetCurrentContext());
        Error(Renderer, "glewInit: %s", glewGetErrorString(glewInitResult));
        return false;
    }
    Info(
        Renderer,
        "glew(%s), fb=%i v(%s) (shader: %i)",
        glewGetString(GLEW_VERSION),
        GL_ARB_framebuffer_object,
        glGetString(GL_VERSION),
        GL_ARB_shader_objects);
#elif defined(USE_GL3W) && !defined(XUO_GL_RUNTIME)
    if (gl3wInit() != 0)
    {
        Error(Renderer, "could not initialize opengl\n");
        return false;
    }
#endif
    // the context is current and the entry points are resolved: complete the
    // capability facts now, before anything queries them (VAO gates, upload
    // formats, art-array copy support)
    glctx_refresh_caps();

    // wrap glGenTextures/glDeleteTextures before any texture exists so every
    // name is tracked from birth (XUO_TRACK_TEXTURES=1 to enable reporting)
    GLTextureTracker_Install();

    Info(Renderer, "Graphics Successfully Initialized");
    Info(Renderer, "Renderer:");
    Info(Renderer, "    Version: %s", glGetString(GL_VERSION));
    Info(Renderer, "     Vendor: %s", glGetString(GL_VENDOR));
    Info(Renderer, "   Renderer: %s", glGetString(GL_RENDERER));
    Info(Renderer, "    Shading: %s", glGetString(GL_SHADING_LANGUAGE_VERSION));

#if defined(USE_GL3) && defined(OGL_DEBUGCONTEXT_ENABLED)
    GLint maxStackDepth;
    glGetIntegerv(GL_MAX_DEBUG_GROUP_STACK_DEPTH, &maxStackDepth);
    Info(Renderer, "    Markers Depth: %d", maxStackDepth);
#endif // #if defined(USE_GL3) && defined(OGL_DEBUGCONTEXT_ENABLED)

#if defined(USE_GL) || defined(XUO_GLES_DESKTOP)
#if defined(OGL_DEBUGCONTEXT_ENABLED) && !defined(XUO_GLES_DESKTOP)
    // debug messages callback needs ogl >= 4.30
    // https://www.khronos.org/registry/OpenGL-Refpages/gl4/html/glDebugMessageControl.xhtml
#if defined(USE_GLEW)
    if (GLEW_KHR_debug)
#else
    if (GL_KHR_debug)
#endif // defined(USE_GLEW)
    {
        SetupOGLDebugMessage();
    }
#endif // OGL_DEBUGCONTEXT_ENABLED

#if defined(XUO_GLES_DESKTOP)
    // ES3 core has framebuffer objects; what matters here is that the loader
    // actually resolved the entry points on this driver
    const auto canUseFrameBuffer =
        (glBindFramebuffer && glDeleteFramebuffers && glFramebufferTexture2D &&
         glGenFramebuffers);
#else
    const auto canUseFrameBuffer =
        (GL_ARB_framebuffer_object && glBindFramebuffer && glDeleteFramebuffers &&
         glFramebufferTexture2D && glGenFramebuffers);
#endif
#else // defined(USE_GL)
    SetupOGLDebugMessage();
    const auto canUseFrameBuffer = true;
#endif // defined(USE_GL)

    if (!canUseFrameBuffer)
    {
        SDL_GL_DestroyContext(SDL_GL_GetCurrentContext());
        Error(Client, "Your graphics card does not support Frame Buffers");
        return false;
    }

    SDL_GL_SetSwapInterval(0); // 1 vsync
    GL_CHECK(glClearStencil(0));
    // glStencilMask(1);
    // glClearColor(0.0f, 0.0f, 0.0f, 1.0f); // Black Background

    GL_CHECK(glClearDepthf(1.0)); // Depth Buffer Setup
    // TODO: gles - init shaders
    // https://www.khronos.org/webgl/wiki/WebGL_and_OpenGL_Differences
    char msg[512];
    // glShaderSource wants the address of a string pointer: hold it locally
    const char *vsSource = g_vShader;
    const char *psSource = g_pShader;
    const auto vs = glCreateShader(GL_VERTEX_SHADER);
    GL_CHECK(glShaderSource(vs, 1, &vsSource, nullptr));
    GL_CHECK(glCompileShader(vs));
    GLint status = GL_TRUE;
    GL_CHECK(glGetShaderiv(vs, GL_COMPILE_STATUS, &status));
#if defined(XUO_EMSC) || defined(XUO_GLES_DESKTOP)
    {
        char vlog[1024] = {};
        glGetShaderInfoLog(vs, sizeof(vlog), nullptr, vlog);
        fprintf(stderr, "VS DIAG: status=%d log='%s'\n", (int)status, vlog);
        fflush(stdout);
    }
#endif
    if (status == GL_FALSE)
    {
        glGetShaderInfoLog(vs, sizeof(msg), nullptr, msg);
        Error(Renderer, "vs compilation: %s", msg);
#if defined(XUO_EMSC) || defined(XUO_GLES_DESKTOP)
        fprintf(stderr, "--- VS SOURCE ---\n%s\n---", g_vShader);
        fflush(stdout);
#endif
    }

    const auto ps = glCreateShader(GL_FRAGMENT_SHADER);
    GL_CHECK(glShaderSource(ps, 1, &psSource, nullptr));
    GL_CHECK(glCompileShader(ps));
    status = GL_TRUE;
    GL_CHECK(glGetShaderiv(ps, GL_COMPILE_STATUS, &status));
#if defined(XUO_EMSC)
    {
        char slog[1024] = {};
        glGetShaderInfoLog(ps, sizeof(slog), nullptr, slog);
        fprintf(stderr, "PS DIAG: status=%d log='%s' version_ok=%d\n",
               (int)status, slog,
               (int)(strstr(g_pShader, "#version 300 es") == g_pShader));
        fflush(stdout);
    }
#endif
    if (status == GL_FALSE)
    {
        glGetShaderInfoLog(ps, sizeof(msg), nullptr, msg);
        Error(Renderer, "ps compilation: %s", msg);
#if defined(XUO_EMSC)
        fprintf(stderr, "--- PS SOURCE ---\n%s\n---", g_pShader);
        fflush(stdout);
#endif
    }

    _pProg = glCreateProgram();
    GL_CHECK(glAttachShader(_pProg, vs));
    GL_CHECK(glAttachShader(_pProg, ps));
    GL_CHECK(glLinkProgram(_pProg));
    status = GL_TRUE;
    GL_CHECK(glGetProgramiv(_pProg, GL_LINK_STATUS, &status));
    if (status == GL_FALSE)
    {
        glGetProgramInfoLog(_pProg, sizeof(msg), nullptr, msg);
        Error(Renderer, "program link: %s", msg);
#if defined(XUO_EMSC)
        fprintf(stderr, "--- LINK FAILED ---\n");
        fflush(stdout);
#endif
    }

    _inPos = glGetAttribLocation(_pProg, "inPos");
    GL_CHECK_ATTRIB(_inPos);
    _inUV = glGetAttribLocation(_pProg, "inUV");
    GL_CHECK_ATTRIB(_inUV);
    _inColor = glGetAttribLocation(_pProg, "inColor");
    GL_CHECK_ATTRIB(_inColor);
    _inNormal = glGetAttribLocation(_pProg, "inNormal");
    GL_CHECK_ATTRIB(_inNormal);
    _uProjectionView = glGetUniformLocation(_pProg, "uProjectionView");
    GL_CHECK_ATTRIB(_uProjectionView);
    _uModel = glGetUniformLocation(_pProg, "uModel");
    GL_CHECK_ATTRIB(_uModel);
    _uTex = glGetUniformLocation(_pProg, "uTex");
    GL_CHECK_ATTRIB(_uTex);
    _uAlphaTestEnabled = glGetUniformLocation(_pProg, "uAlphaTestEnabled");
    GL_CHECK_ATTRIB(_uAlphaTestEnabled);
    _uAlphaRef = glGetUniformLocation(_pProg, "uAlphaRef");
    GL_CHECK_ATTRIB(_uAlphaRef);
    _uDrawMode = glGetUniformLocation(_pProg, "drawMode");
    GL_CHECK_ATTRIB(_uDrawMode);
    _uColors = glGetUniformLocation(_pProg, "colors");
    GL_CHECK_ATTRIB(_uColors);
    _uCircleTrans = glGetUniformLocation(_pProg, "uCircleTrans");
    GL_CHECK_ATTRIB(_uCircleTrans);
    _uViewport = glGetUniformLocation(_pProg, "uViewport");
    GL_CHECK_ATTRIB(_uViewport);
    _uTexArray = glGetUniformLocation(_pProg, "uTexArray");
    GL_CHECK_ATTRIB(_uTexArray);
    _uSunDir = glGetUniformLocation(_pProg, "uSunDir");
    GL_CHECK_ATTRIB(_uSunDir);
    _uRimLight = glGetUniformLocation(_pProg, "uRimLight");
    GL_CHECK_ATTRIB(_uRimLight);
    _inLayer = glGetAttribLocation(_pProg, "inLayer");
    GL_CHECK_ATTRIB(_inLayer);
    GL_CHECK(glUseProgram(_pProg));

    // clang-format off
    const GenericVertex data[] = {
        { { -1.0f, -1.0f }, 0.0f, { 0.0f, 0.0f }, 0xffff00ff, { 0.0f, 0.0f, 1.0f }, -1 },
        { { -1.0f,  1.0f }, 0.0f, { 0.0f, 1.0f }, 0xffff00ff, { 0.0f, 0.0f, 1.0f }, -1 },
        { {  1.0f,  1.0f }, 0.0f, { 1.0f, 1.0f }, 0xffff00ff, { 0.0f, 0.0f, 1.0f }, -1 },
        { {  1.0f, -1.0f }, 0.0f, { 1.0f, 1.0f }, 0xffff00ff, { 0.0f, 0.0f, 1.0f }, -1 },
    };
    const unsigned int idx[] = { 0, 1, 2, 3 };
    if (glctx_caps_get()->has_vao)
    {
        GL_CHECK(glGenVertexArrays(1, &_vao));
        GL_CHECK(glBindVertexArray(_vao));
    }
    GL_CHECK(glGenBuffers(2, _vibuffers));
    GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, _vibuffers[0]));
    GL_CHECK(glBufferData(GL_ARRAY_BUFFER, 4 * sizeof(GenericVertex), data, GL_STATIC_DRAW));
    GL_CHECK(glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, _vibuffers[1]));
    GL_CHECK(glBufferData(GL_ELEMENT_ARRAY_BUFFER, 4 * sizeof(unsigned int), idx, GL_STATIC_DRAW));

    GL_CHECK(glEnableVertexAttribArray(_inPos));
    GL_CHECK(glEnableVertexAttribArray(_inUV));
    GL_CHECK(glEnableVertexAttribArray(_inColor));
    GL_CHECK(glEnableVertexAttribArray(_inNormal));
    GL_CHECK(glVertexAttribPointer(_inPos, 3, GL_FLOAT, GL_FALSE, sizeof(GenericVertex), (GLvoid*)OFFSETOF(GenericVertex, pos)));
    GL_CHECK(glVertexAttribPointer(_inUV, 2, GL_FLOAT, GL_FALSE, sizeof(GenericVertex), (GLvoid*)OFFSETOF(GenericVertex, uv)));
    GL_CHECK(glVertexAttribPointer(_inColor, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GenericVertex), (GLvoid*)OFFSETOF(GenericVertex, col)));
    GL_CHECK(glVertexAttribPointer(_inNormal, 3, GL_FLOAT, GL_FALSE, sizeof(GenericVertex), (GLvoid*)OFFSETOF(GenericVertex, normal)));

    GL_CHECK(glGenTextures(1, &_defaultTex));
    GL_CHECK(glBindTexture(GL_TEXTURE_2D, _defaultTex));
    GL_CHECK(glTexImage2D(GL_TEXTURE_2D, 0,GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, _missingTexture));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));

    GL_CHECK(glGenTextures(1, &_whiteTex));
    GL_CHECK(glBindTexture(GL_TEXTURE_2D, _whiteTex));
    GL_CHECK(glTexImage2D(GL_TEXTURE_2D, 0,GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, _whiteTexture));
    // no mipmaps are allocated, the default GL_NEAREST_MIPMAP_LINEAR filter
    // would make this texture incomplete and sample as black (GL3 core)
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));

    // Set texture unit to 0 once during initialization (never needs to change)
    GL_CHECK(glUniform1i(_uTex, 0)); // texture unit 0
    // texture array lives on texture unit 1 (unit 0 is the sampler2D path);
    GL_CHECK(glUniform1i(_uTexArray, 1));
    GL_CHECK(glUniform1i(_uDrawMode, SDM_NO_COLOR)); // default draw mode
    static const float initialColors[96] = { 0.0f };
    GL_CHECK(glUniform1fv(_uColors, 96, initialColors)); // Initial color palette
    GL_CHECK(glUniform1i(_uAlphaTestEnabled, 0)); // Alpha test disabled initially
    GL_CHECK(glUniform1f(_uAlphaRef, 0.0f)); // Initial alpha reference value
    if (_uSunDir >= 0)
    {
        GL_CHECK(glUniform3f(_uSunDir, -1.0f, -1.0f, 0.5f)); // Classic default sun vector
    }
    if (_uRimLight >= 0)
    {
        GL_CHECK(glUniform4f(_uRimLight, 0.0f, 0.0f, 0.0f, 0.0f)); // Rim lighting off in Classic
    }

    // Initialize model matrix to identity
    glm::mat4 identity(1.0f);
    GL_CHECK(glUniformMatrix4fv(_uModel, 1, false, glm::value_ptr(identity)));
    GL_CHECK(glDrawArrays(GL_TRIANGLE_FAN, 0, 4));
    // clang-format on

    // Initialize persistent vertex buffers for optimized rendering
    Render_InitVertexBuffers();
#if defined(XUO_EMSC)
    // a browser-owned webgl handle (fallback path above) is not an SDL
    // context: SDL_GL_GetCurrentContext reports null and would wipe it
    if (g_render.context == nullptr)
        g_render.context = SDL_GL_GetCurrentContext();
    if (g_render.context == nullptr)
        g_render.context = (SDL_GLContext)(uintptr_t)emscripten_webgl_get_current_context();
#else
    g_render.context = SDL_GL_GetCurrentContext();
#endif
    g_render.window = window;
    RenderState_SetPixelScale(Render_GetDefaultPixelScale());
    Render_HDArrayInitCaps();
    Render_WarmUpShaderPipelines();
    HD2DShadows_Init();
    // Initialize optional non-blocking GPU timer queries (XUO_GPU_TIMER=1)
    // after warm-up so startup warm-up draws do not pollute frame 1 timings.
    Render_GpuTimerBeginFrame();
    return true;
}

// retired art-array versions: a grow can land mid-frame while a batch keyed
// on the outgoing texture is still pending (its flush binds the key's name),
// and the indirect-rendering mode records draws against it for the whole
// frame - so the old array stays alive until the frame boundary retires it.
// Only ever pushed on the ES-capable builds (the array does not exist on GL1)
static std::vector<texture_handle_t> s_artArrayRetired;

static void Render_GpuTimerShutdown();

void Render_Shutdown()
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        g_render.shutdown = true;
        RenderGPUExecute_Shutdown();
        RenderGPUDevice_Shutdown();
        g_render.window = nullptr;
        return;
    }
#endif
    Render_GpuTimerShutdown();
    Render_HDArrayShutdown();
    HD2DLighting_Shutdown();
    HD2DPassHost_Shutdown();
    HD2DShadows_Shutdown();
    g_render.shutdown = true;
    Render_CleanupVertexBuffers();
    s_artArrayRetired.clear(); // context is going away regardless
    if (g_render.context != nullptr)
    {
        SDL_GL_DestroyContext(g_render.context);
        g_render.context = nullptr;
    }
}

bool HACKRender_SetViewParams(const SetViewParamsCmd &cmd)
{
    ScopedPerfMarker(__FUNCTION__);

    // game viewport isn't scaled, if the OS window is smaller than scene_y + scene_height, bottom will
    // be negative by this difference
    int needed_height = cmd.scene_y + cmd.scene_height;
    int bottom = cmd.window_height - needed_height;

    const float ps = (g_renderCmdList != nullptr &&
                      g_renderCmdList->state.framebuffer.handle != RENDER_FRAMEBUFFER_INVALID &&
                      g_renderCmdList->state.framebuffer.handle != 0)
                         ? hd2d_pixel_scale_clamp(g_renderCmdList->state.pixelScale)
                         : Render_GetDefaultPixelScale();
    int physVp[4] = { 0, 0, 0, 0 };
    hd2d_pixel_scale_rect(cmd.scene_x, bottom, cmd.scene_width, cmd.scene_height, ps, physVp);
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        int gpuPhysVp[4] = { 0, 0, 0, 0 };
        hd2d_pixel_scale_rect(
            cmd.scene_x, cmd.scene_y, cmd.scene_width, cmd.scene_height, ps, gpuPhysVp);
        const auto projection = glm::orthoZO(
            float(cmd.scene_x),
            float(cmd.scene_x + cmd.scene_width),
            float(cmd.scene_y + cmd.scene_height),
            float(cmd.scene_y),
            float(cmd.camera_nearZ),
            float(cmd.camera_farZ));
        if (g_renderCmdList != nullptr)
        {
            g_renderCmdList->state.viewport.left = cmd.scene_x;
            g_renderCmdList->state.viewport.right = cmd.scene_x + cmd.scene_width;
            g_renderCmdList->state.viewport.bottom = bottom;
            g_renderCmdList->state.viewport.top = cmd.scene_y;
            g_renderCmdList->state.viewport.nearZ = cmd.camera_nearZ;
            g_renderCmdList->state.viewport.farZ = cmd.camera_farZ;
            g_renderCmdList->state.viewport.sceneHeight = cmd.scene_height;
            g_renderCmdList->state.viewport.scale = 1.0f;
            g_renderCmdList->state.viewport.proj_flipped_y = false;
            g_renderCmdList->state.pixelScale = ps;
            g_renderCmdList->state.appliedViewportPixelScale = ps;
            g_renderCmdList->state.viewportUniform[0] = float(gpuPhysVp[0]);
            g_renderCmdList->state.viewportUniform[1] = float(gpuPhysVp[1]);
            memcpy(
                g_renderCmdList->state.projection,
                glm::value_ptr(projection),
                sizeof(g_renderCmdList->state.projection));
        }
        return true;
    }
#endif
    GL_CHECK(glViewport(physVp[0], physVp[1], physVp[2], physVp[3]));
    // TODO: gles - ortho viewparms hack
    const auto projection = glm::ortho(
        float(cmd.scene_x),
        float(cmd.scene_x + cmd.scene_width),
        float(cmd.scene_y + cmd.scene_height),
        float(cmd.scene_y),
        float(cmd.camera_nearZ),
        float(cmd.camera_farZ));
    // Set projection for basic shader
    GL_CHECK(glUseProgram(_pProg));
    GL_CHECK(glUniformMatrix4fv(_uProjectionView, 1, false, glm::value_ptr(projection)));
    GL_CHECK(glUniform2f(_uViewport, float(physVp[0]), float(physVp[1])));
    if (g_renderCmdList != nullptr)
    {
        g_renderCmdList->state.pixelScale = ps;
        g_renderCmdList->state.appliedViewportPixelScale = ps;
        g_renderCmdList->state.viewportUniform[0] = float(physVp[0]);
        g_renderCmdList->state.viewportUniform[1] = float(physVp[1]);
        g_renderCmdList->state.currentProgram = (uint32_t)_pProg;
        memcpy(
            g_renderCmdList->state.projection,
            glm::value_ptr(projection),
            sizeof(g_renderCmdList->state.projection));
    }
    return true;
}

bool HACKRender_GetFrameBuffer(RenderCmdList *cmdList, frame_buffer_t *currFb)
{
    assert(currFb);
    *currFb = cmdList->state.framebuffer;
    return true;
}

static double s_lastSwapWaitMs = 0.0;
static void Render_GpuTimerOnSwapPre();
static void Render_GpuTimerOnSwapPost();

void Render_SwapBuffers()
{
    HD2DShadows_OnEndFrame();
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        const bool presented = RenderGPUExecute_ConsumeFramePresented();
        if (!presented && RenderGPUDevice_HasPendingCopies())
        {
            SDL_GPUDevice *device = RenderGPUDevice_GetDevice();
            if (device != nullptr)
            {
                SDL_GPUCommandBuffer *cmdBuf = SDL_AcquireGPUCommandBuffer(device);
                if (cmdBuf != nullptr)
                {
                    SDL_GPUCopyPass *copyPass = SDL_BeginGPUCopyPass(cmdBuf);
                    if (copyPass != nullptr)
                    {
                        RenderGPUDevice_FlushPendingCopies(copyPass);
                        SDL_EndGPUCopyPass(copyPass);
                    }
                    SDL_SubmitGPUCommandBuffer(cmdBuf);
                }
            }
        }
        RenderGPUDevice_OnEndFrame();
        return;
    }
#endif
    GLTextureTracker_OnFrame();
    // submit any pending batched quads: the last draws of a frame (e.g. the
    // mouse cursor on the login screens) would otherwise be deferred past
    // the swap and never reach the screen
    if (g_renderCmdList != nullptr && g_renderCmdList->immediateMode)
    {
        RenderBatch_Flush(&g_renderCmdList->state);
    }
    // Advance HD array frame epoch after all batches for this frame have flushed
    // so same-frame pinned slots become eligible for LRU eviction on subsequent frames.
    Render_HDArrayOnEndFrame();

    // start the next frame on a fresh buffer region: orphaning the storage
    // here lets the driver rename it while the GPU may still be reading the
    // previous frame's data, avoiding per-draw implicit syncs on overwrite
    if (g_vboOffset != 0)
    {
        GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, g_drawVBO));
        GL_CHECK(glBufferData(GL_ARRAY_BUFFER, g_vboSize, nullptr, GL_DYNAMIC_DRAW));
        g_vboOffset = 0;
    }

    // retire old art-array versions: every command referencing them was
    // submitted above (see the grow path)
    if (!s_artArrayRetired.empty())
    {
        GL_CHECK(glDeleteTextures(
            (GLsizei)s_artArrayRetired.size(), s_artArrayRetired.data()));
        s_artArrayRetired.clear();
    }

    // Close the current frame's non-blocking GL_TIME_ELAPSED query before swap
    // wait and poll previously submitted queries without stalling.
    Render_GpuTimerOnSwapPre();

    static const bool fpsLogEnabled = getenv("XUO_FPS_LOG") != nullptr;
    const uint64_t swapStart = fpsLogEnabled ? SDL_GetPerformanceCounter() : 0;
#if defined(XUO_EMSC)
    // the canvas is an OffscreenCanvas whose WebGL context swaps implicitly
    // when the current frame callback (this worker's main loop) exits - the
    // commit is only meaningful for proxied/offscreen-FBO contexts and is a
    // no-op (-3) here
    emscripten_webgl_commit_frame();
#else
    SDL_GL_SwapWindow(g_render.window);
#endif
    if (fpsLogEnabled)
    {
        const uint64_t swapEnd = SDL_GetPerformanceCounter();
        static const uint64_t perfFreq = SDL_GetPerformanceFrequency();
        if (perfFreq > 0 && swapEnd >= swapStart)
        {
            s_lastSwapWaitMs += double(swapEnd - swapStart) * 1000.0 / double(perfFreq);
        }
    }

    // Arm the next frame's GL_TIME_ELAPSED query after swap.
    Render_GpuTimerOnSwapPost();
}

#if defined(__APPLE__)
static bool TryUploadMappedVertices(const void *data, size_t size)
{
    using MapBufferRange = void *(APIENTRY *)(GLenum, GLintptr, GLsizeiptr, GLbitfield);
    using UnmapBuffer = GLboolean (APIENTRY *)(GLenum);
    static const auto map = reinterpret_cast<MapBufferRange>(SDL_GL_GetProcAddress("glMapBufferRange"));
    static const auto unmap = reinterpret_cast<UnmapBuffer>(SDL_GL_GetProcAddress("glUnmapBuffer"));
    static bool enabled = map && unmap && !getenv("XUO_GL_LEGACY_UPLOAD");
    if (!enabled || size == 0)
    {
        return false;
    }

    // The offset only advances within the current store. Wrapping and frame
    // boundaries orphan the store before reuse while earlier draws are in flight.
    constexpr auto access = GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_UNSYNCHRONIZED_BIT;
    auto *destination = map(GL_ARRAY_BUFFER, g_vboOffset, size, access);
    if (!destination)
    {
        return false;
    }

    memcpy(destination, data, size);
    if (unmap(GL_ARRAY_BUFFER))
    {
        return true;
    }

    // GL marks the store invalid on unmap failure. Start with fresh storage
    // and retry this upload through the existing path.
    Warning(Renderer, "Mapped vertex buffer became invalid, falling back to glBufferSubData");
    enabled = false;
    GL_CHECK(glBufferData(GL_ARRAY_BUFFER, g_vboSize, nullptr, GL_DYNAMIC_DRAW));
    g_vboOffset = 0;
    return false;
}
#endif

size_t Render_UploadVertices(const void *data, size_t size)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        (void)data;
        (void)size;
        return 0;
    }
#endif
    if (g_vboOffset + size > g_vboSize)
    {
        // frame data exceeded the ring capacity, orphan and wrap
        GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, g_drawVBO));
        GL_CHECK(glBufferData(GL_ARRAY_BUFFER, g_vboSize, nullptr, GL_DYNAMIC_DRAW));
        g_vboOffset = 0;
    }

    GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, g_drawVBO));
#if defined(__APPLE__)
    if (!TryUploadMappedVertices(data, size))
#endif
    {
        GL_CHECK(glBufferSubData(GL_ARRAY_BUFFER, g_vboOffset, size, data));
    }

    const size_t offset = g_vboOffset;
    g_vboOffset += size;
    g_frameStats.vertexUploads++;
    g_frameStats.bytesUploaded += size;
    return offset;
}

void Render_BindVertexRange(size_t byteOffset)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        (void)byteOffset;
        return;
    }
#endif
    GL_CHECK(glVertexAttribPointer(
        _inPos, 3, GL_FLOAT, GL_FALSE, sizeof(GenericVertex), (GLvoid *)(byteOffset + OFFSETOF(GenericVertex, pos))));
    GL_CHECK(glVertexAttribPointer(
        _inUV, 2, GL_FLOAT, GL_FALSE, sizeof(GenericVertex), (GLvoid *)(byteOffset + OFFSETOF(GenericVertex, uv))));
    GL_CHECK(glVertexAttribPointer(
        _inColor,
        4,
        GL_UNSIGNED_BYTE,
        GL_TRUE,
        sizeof(GenericVertex),
        (GLvoid *)(byteOffset + OFFSETOF(GenericVertex, col))));
    GL_CHECK(glVertexAttribPointer(
        _inNormal,
        3,
        GL_FLOAT,
        GL_FALSE,
        sizeof(GenericVertex),
        (GLvoid *)(byteOffset + OFFSETOF(GenericVertex, normal))));
    GL_CHECK(glVertexAttribPointer(
        _inLayer,
        1,
        GL_FLOAT,
        GL_FALSE,
        sizeof(GenericVertex),
        (GLvoid *)(byteOffset + OFFSETOF(GenericVertex, layer))));
}

bool Render_InitVertexBuffers()
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return true;
    }
#endif
    ScopedPerfMarker(__FUNCTION__);

    // VBO size based on GenericVertex format (now includes normal)
    g_vboSize = MAX_VERTICES * sizeof(GenericVertex);

    if (glctx_caps_get()->has_vao)
    {
        GL_CHECK(glGenVertexArrays(1, &g_drawVAO));
        GL_CHECK(glBindVertexArray(g_drawVAO));
    }

    GL_CHECK(glGenBuffers(1, &g_drawVBO));
    GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, g_drawVBO));
    GL_CHECK(glBufferData(GL_ARRAY_BUFFER, g_vboSize, nullptr, GL_DYNAMIC_DRAW));

    // Set up vertex attributes for unified GenericVertex format
    GL_CHECK(glEnableVertexAttribArray(_inPos));
    GL_CHECK(glVertexAttribPointer(_inPos, 3, GL_FLOAT, GL_FALSE, sizeof(GenericVertex), (GLvoid*)OFFSETOF(GenericVertex, pos)));
    GL_CHECK(glEnableVertexAttribArray(_inUV));
    GL_CHECK(glVertexAttribPointer(_inUV, 2, GL_FLOAT, GL_FALSE, sizeof(GenericVertex), (GLvoid*)OFFSETOF(GenericVertex, uv)));
    GL_CHECK(glEnableVertexAttribArray(_inColor));
    GL_CHECK(glVertexAttribPointer(_inColor, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GenericVertex), (GLvoid*)OFFSETOF(GenericVertex, col)));
    GL_CHECK(glEnableVertexAttribArray(_inNormal));
    GL_CHECK(glVertexAttribPointer(_inNormal, 3, GL_FLOAT, GL_FALSE, sizeof(GenericVertex), (GLvoid*)OFFSETOF(GenericVertex, normal)));
    GL_CHECK(glEnableVertexAttribArray(_inLayer));
    GL_CHECK(glVertexAttribPointer(_inLayer, 1, GL_FLOAT, GL_FALSE, sizeof(GenericVertex), (GLvoid*)OFFSETOF(GenericVertex, layer)));

    if (glctx_caps_get()->has_vao)
    {
        GL_CHECK(glBindVertexArray(0));
    }

    Info(Renderer, "Persistent vertex buffers initialized: %zu bytes (%zu vertices)", g_vboSize, MAX_VERTICES);
    return true;
}

void Render_CleanupVertexBuffers()
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return;
    }
#endif
    ScopedPerfMarker(__FUNCTION__);

    if (g_drawVBO != 0)
    {
        GL_CHECK(glDeleteBuffers(1, &g_drawVBO));
        g_drawVBO = 0;
    }

    if (glctx_caps_get()->has_vao && g_drawVAO != 0)
    {
        GL_CHECK(glDeleteVertexArrays(1, &g_drawVAO));
        g_drawVAO = 0;
    }

    g_vboSize = 0;
}

uint32_t Render_ShaderUniformTypeToSize(ShaderUniformType type)
{
    static uint32_t s_uniformTypeToSize[] = {
        uint32_t(sizeof(int32_t)),    // ShaderUniformType::ShaderUniformType_Int1
        uint32_t(sizeof(float)),      // ShaderUniformType::ShaderUniformType_Float1
        uint32_t(sizeof(float) * 2),  // ShaderUniformType::ShaderUniformType_Float2
        uint32_t(sizeof(float) * 3),  // ShaderUniformType::ShaderUniformType_Float3
        uint32_t(sizeof(float) * 4),  // ShaderUniformType::ShaderUniformType_Float4
        uint32_t(sizeof(float) * 16), // ShaderUniformType::ShaderUniformType_Mat4
        0xffffffff,                   // ShaderUniformType::ShaderUniformType_Float1V
    };

    assert(type < ShaderUniformType_VariableFirst);

    static_assert(
        countof(s_uniformTypeToSize) == ShaderUniformType::ShaderUniformType_Count,
        "missing uniform types");

    return s_uniformTypeToSize[type];
}

bool Render_CreateShaderPipeline(
    const char *vertexShaderSource, const char *fragmentShaderSource, ShaderPipeline *pipeline)
{
    if (g_render.shutdown || g_render.context == nullptr)
    {
        return false; // GL context is gone, GL resource release is irrelevant
    }
    assert(vertexShaderSource);
    assert(fragmentShaderSource);
    assert(pipeline);

    auto validate_shader_compile = [](GLuint shader) {
        auto val = GL_FALSE;
        GL_CHECK(glGetShaderiv(shader, GL_COMPILE_STATUS, &val));
        if (val != GL_TRUE)
        {
            GLint logLength = 0;
            GL_CHECK(glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &logLength));
            if (logLength > 0)
            {
                auto *compileLog = (GLchar *)malloc(size_t(logLength) * sizeof(GLchar));
                assert(compileLog);
                glGetShaderInfoLog(shader, logLength, nullptr, compileLog);
                Error(Renderer, "shader compilation error, compile log:\n%s", compileLog);
                free(compileLog);
            }
            return false;
        }
        return true;
    };

    auto validate_program = [](GLuint program, GLenum validation_type) {
        assert(validation_type == GL_LINK_STATUS || validation_type == GL_VALIDATE_STATUS);
        auto val = GL_FALSE;
        GL_CHECK(glGetProgramiv(program, validation_type, &val));
        if (val != GL_TRUE)
        {
            GLint logLength = 0;
            GL_CHECK(glGetProgramiv(program, GL_INFO_LOG_LENGTH, &logLength));
            if (logLength > 0)
            {
                auto *programLog = (GLchar *)malloc(size_t(logLength) * sizeof(GLchar));
                assert(programLog);
                glGetProgramInfoLog(program, logLength, nullptr, programLog);
                Error(Renderer, "program log:\n%s", programLog);
                free(programLog);
            }
            return false;
        }
        return true;
    };

    auto link_program = [&](GLuint program) {
        GL_CHECK(glLinkProgram(program));
        if (!validate_program(program, GL_LINK_STATUS))
        {
            Error(Renderer, "shader link failed");
            return false;
        }
        // note: sampler-unit assignment (uTex=0, uTexArray=1) happens after
        // this point; validating before that would report a unit conflict
        return true;
    };

    auto create_shader =
        [&](GLuint program, GLenum shaderType, const GLchar *source, GLuint *shader) {
            *shader = glCreateShader(shaderType);
            if (*shader == 0)
            {
                *shader = RENDER_SHADERHANDLE_INVALID;
                return false;
            }

            GL_CHECK(glShaderSource(*shader, 1, &source, nullptr));
            GL_CHECK(glCompileShader(*shader));

            if (!validate_shader_compile(*shader))
            {
                GL_CHECK(glDeleteShader(*shader));
                *shader = RENDER_SHADERHANDLE_INVALID;
                return false;
            }

            GL_CHECK(glAttachShader(program, *shader));
            return true;
        };

    auto cleanup_failed = [](ShaderPipeline &failedPip) {
        for (auto &handle : failedPip.shaders)
        {
            if (handle != RENDER_SHADERHANDLE_INVALID && handle != 0)
            {
                GL_CHECK(glDeleteShader(handle));
                handle = RENDER_SHADERHANDLE_INVALID;
            }
        }
        if (failedPip.program != RENDER_SHADERPROGRAM_INVALID && failedPip.program != 0)
        {
            GL_CHECK(glDeleteProgram(failedPip.program));
        }
        failedPip = ShaderPipeline{};
    };

    GLint prevProgram = 0;
    GL_CHECK(glGetIntegerv(GL_CURRENT_PROGRAM, &prevProgram));

    ShaderPipeline &pip = *pipeline;
    pip = ShaderPipeline{};
    const GLuint createdProgram = glCreateProgram();
    if (createdProgram == 0)
    {
        return false;
    }
    pip.program = createdProgram;

    if (!create_shader(
            pip.program,
            GL_VERTEX_SHADER,
            vertexShaderSource,
            &pip.shaders[ShaderStage::ShaderStage_VertexShader]))
    {
        cleanup_failed(pip);
        return false;
    }

    if (!create_shader(
            pip.program,
            GL_FRAGMENT_SHADER,
            fragmentShaderSource,
            &pip.shaders[ShaderStage::ShaderStage_FragmentShader]))
    {
        cleanup_failed(pip);
        return false;
    }

    if (!link_program(pip.program))
    {
        cleanup_failed(pip);
        return false;
    }

    // the shared fragment source has a sampler2D (unit 0) and a
    // sampler2DArray (unit 1); assign the units right after the link and
    // BEFORE the validate, which checks for unit conflicts
    GL_CHECK(glUseProgram(pip.program));
    GLint texLoc = glGetUniformLocation(pip.program, "uTex");
    GLint arrayLoc = glGetUniformLocation(pip.program, "uTexArray");
    GLint viewportLoc = glGetUniformLocation(pip.program, "uViewport");
    GLint circleLoc = glGetUniformLocation(pip.program, "uCircleTrans");
    if (texLoc >= 0)
    {
        GL_CHECK(glUniform1i(texLoc, 0));
    }
    if (arrayLoc >= 0)
    {
        GL_CHECK(glUniform1i(arrayLoc, 1));
    }
    if (viewportLoc >= 0)
    {
        GL_CHECK(glUniform2f(viewportLoc, 0.0f, 0.0f));
    }
    if (circleLoc >= 0)
    {
        GL_CHECK(glUniform3f(circleLoc, 0.0f, 0.0f, -1.0f)); // disabled
    }

    // Core Profile (macOS OpenGL 4.1) requires a non-zero VAO to be bound
    // during glValidateProgram; bind g_drawVAO temporarily if VAO 0 is active.
    GLint savedVao = 0;
    bool reboundVao = false;
    if (glctx_caps_get()->has_vao && g_drawVAO != 0)
    {
        GL_CHECK(glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &savedVao));
        if (savedVao == 0)
        {
            GL_CHECK(glBindVertexArray(g_drawVAO));
            reboundVao = true;
        }
    }

    GL_CHECK(glValidateProgram(pip.program));
    const bool valid = validate_program(pip.program, GL_VALIDATE_STATUS);

    if (reboundVao)
    {
        GL_CHECK(glBindVertexArray((GLuint)savedVao));
    }

    const GLuint restoreProg = (prevProgram != 0) ? (GLuint)prevProgram : (GLuint)_pProg;
    GL_CHECK(glUseProgram(restoreProg));

    if (!valid)
    {
        cleanup_failed(pip);
        return false;
    }

    return true;
}

bool Render_DestroyShaderPipeline(ShaderPipeline *pipeline)
{
    assert(pipeline);
    if (g_render.shutdown || g_render.context == nullptr)
    {
        *pipeline = ShaderPipeline{};
        return false;
    }
    if (pipeline->program != RENDER_SHADERPROGRAM_INVALID && pipeline->program != 0)
    {
        for (auto handle : pipeline->shaders)
        {
            if (handle != RENDER_SHADERHANDLE_INVALID && handle != 0)
            {
                GL_CHECK(glDeleteShader(handle));
            }
        }

        GL_CHECK(glDeleteProgram(pipeline->program));
    }

    *pipeline = ShaderPipeline{};
    return true;
}

uint32_t Render_GetUniformId(ShaderPipeline *pipeline, const char *uniform)
{
    assert(pipeline);
    assert(uniform);
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return RENDER_SHADERUNIFORMID_INVALID;
    }
#endif

    if (pipeline->program == RENDER_SHADERPROGRAM_INVALID || pipeline->program == 0)
    {
        return RENDER_SHADERUNIFORMID_INVALID;
    }

    if (pipeline->uniformCount + 1 > countof(pipeline->uniforms))
    {
        Error(
            Renderer,
            "Not enough space for shader uniforms. Increase RENDER_MAX_SHADERPIPELINE_UNIFORM (%d)",
            RENDER_MAX_SHADERPIPELINE_UNIFORM);
        assert(false);
        return RENDER_SHADERUNIFORMID_INVALID;
    }

    auto uniformId = pipeline->uniformCount;
    pipeline->uniformCount++;

    const GLint loc = glGetUniformLocation(pipeline->program, uniform);
    pipeline->uniforms[uniformId].location =
        (loc >= 0) ? uint32_t(loc) : RENDER_SHADERUNIFORMLOC_INVALID;

    return uniformId;
}

texture_handle_t Render_CreateTexture2D(
    uint32_t width,
    uint32_t height,
    TextureGPUFormat gpuFormat,
    void *pixels,
    TextureFormat pixelsFormat)
{
    if (g_render.shutdown)
    {
        return RENDER_TEXTUREHANDLE_INVALID;
    }
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return RenderGPUDevice_CreateTexture2D(width, height, gpuFormat, pixels, pixelsFormat);
    }
#endif
    static GLenum s_gpuFormatToOGLFormat[] = {
        GL_RGBA4,   // RGBA4
        GL_RGB5_A1, // RGB5_A1
        GL_RGBA8,   // RGBA8
        GL_RGBA16F, // RGBA16F
    };
    static_assert(
        countof(s_gpuFormatToOGLFormat) == TextureGPUFormat::TextureGPUFormat_Count,
        "missing texture GPU formats");

    // The upload byte order follows the context, not the build: desktop GL
    // takes the packed BGRA the game produces directly, while ES has neither
    // GL_BGRA nor the *_REV packed types and needs the RGBA expansion below.
    const bool desktopPixelFormats = !glctx_caps_get()->is_es;

    static GLenum s_pixelFormatDesktop[] = {
        GL_UNSIGNED_INT_8_8_8_8,       // TextureFormat_Unsigned_RGBA8
        GL_UNSIGNED_SHORT_1_5_5_5_REV, // TextureFormat_Unsigned_A1_BGR5
    };
    static GLenum s_pixelFormatES[] = {
        GL_UNSIGNED_BYTE, // TextureFormat_Unsigned_RGBA8
        GL_UNSIGNED_BYTE, // TextureFormat_Unsigned_A1_BGR5 (converted below)
    };
    GLenum *pixelFormatTable = desktopPixelFormats ? s_pixelFormatDesktop : s_pixelFormatES;

    // ES: the incoming pixels are BGRA-ordered (A1BGR5 for the 16-bit path,
    // matching the desktop GL reading of the same data); expand/swizzle to
    // RGBA bytes and upload as GL_RGBA + GL_UNSIGNED_BYTE.
    GLenum imgFormat = desktopPixelFormats ? GL_BGRA : GL_RGBA;
    GLenum pixelType = pixelFormatTable[pixelsFormat];

    if (pixels == nullptr &&
        (gpuFormat == TextureGPUFormat::TextureGPUFormat_RGBA16F ||
         gpuFormat == TextureGPUFormat::TextureGPUFormat_RGBA8))
    {
        imgFormat = GL_RGBA;
        pixelType = (gpuFormat == TextureGPUFormat::TextureGPUFormat_RGBA16F)
                        ? GL_HALF_FLOAT
                        : GL_UNSIGNED_BYTE;
    }

    std::vector<uint8_t> converted;
    if (!desktopPixelFormats && pixels != nullptr)
    {
        const size_t count = size_t(width) * height;
        if (pixelsFormat == TextureFormat_Unsigned_A1_BGR5)
        {
            // ARGB1555 (bit15 = alpha, 14-10 = R, 9-5 = G, 4-0 = B) - the
            // same field mapping the desktop GL_BGRA + 1_5_5_5_REV upload
            // produces. The RGBA8 format arrives ready (no swizzle).
            converted.resize(count * 4);
            const auto *src = static_cast<const uint16_t *>(pixels);
            for (size_t i = 0; i < count; ++i)
            {
                const uint32_t c = src[i];
                converted[i * 4 + 0] = uint8_t((((c >> 10) & 0x1f) * 255 + 15) / 31);
                converted[i * 4 + 1] = uint8_t((((c >> 5) & 0x1f) * 255 + 15) / 31);
                converted[i * 4 + 2] = uint8_t(((c & 0x1f) * 255 + 15) / 31);
                converted[i * 4 + 3] = (c & 0x8000) != 0 ? 0xff : 0x00;
            }
            pixels = converted.data();
        }
    }

    texture_handle_t tex = RENDER_TEXTUREHANDLE_INVALID;

    GL_CHECK(glPixelStorei(GL_UNPACK_ALIGNMENT, 1));
    //GL_CHECK(glBindTexture(GL_TEXTURE_2D, 0));
    GL_CHECK(glGenTextures(1, &tex));
    GLTextureTracker_OnBind("CreateTexture2D", tex);
    GL_CHECK(glBindTexture(GL_TEXTURE_2D, tex));
    //GL_CHECK(glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE));

    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
    //GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
    //GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
    GL_CHECK(glTexImage2D(
        GL_TEXTURE_2D,
        0,
        s_gpuFormatToOGLFormat[gpuFormat],
        width,
        height,
        0,
        imgFormat,
        pixelType,
        pixels));

    return tex;
}

frame_buffer_t Render_CreateFrameBuffer(
    uint32_t width, uint32_t height, TextureGPUFormat colorFormat, bool withDepthStencil)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        if (g_render.shutdown || width == 0 || height == 0)
        {
            return frame_buffer_t{};
        }
        return RenderGPUDevice_CreateFrameBuffer(width, height, colorFormat, withDepthStencil);
    }
#endif
    if (g_render.shutdown || g_render.context == nullptr || width == 0 || height == 0)
    {
        return frame_buffer_t{}; // default = invalid handles, GL context is gone
    }

    GLint savedTex = 0;
    GLint savedFb = 0;
    GLint savedRbo = 0;
    GL_CHECK(glGetIntegerv(GL_TEXTURE_BINDING_2D, &savedTex));
    GL_CHECK(glGetIntegerv(GL_FRAMEBUFFER_BINDING, &savedFb));
    if (withDepthStencil)
    {
        GL_CHECK(glGetIntegerv(GL_RENDERBUFFER_BINDING, &savedRbo));
    }

    texture_handle_t texture = RENDER_TEXTUREHANDLE_INVALID;
    framebuffer_handle_t handle = RENDER_FRAMEBUFFER_INVALID;
    renderbuffer_handle_t rbo = RENDER_RENDERBUFFER_INVALID;

    GL_CHECK(glPixelStorei(GL_UNPACK_ALIGNMENT, 1));
    GL_CHECK(glGenTextures(1, &texture));
    GLTextureTracker_OnBind("CreateFrameBuffer", texture);
    GL_CHECK(glBindTexture(GL_TEXTURE_2D, texture));

    GLenum internalFormat = GL_RGBA8;
    GLenum srcFormat = GL_RGBA;
    GLenum srcType = GL_UNSIGNED_BYTE;
    switch (colorFormat)
    {
        case TextureGPUFormat::TextureGPUFormat_RGBA16F:
            internalFormat = GL_RGBA16F;
            srcFormat = GL_RGBA;
            srcType = GL_HALF_FLOAT;
            break;
        case TextureGPUFormat::TextureGPUFormat_RGBA4:
            internalFormat = GL_RGBA4;
            srcFormat = GL_RGBA;
            srcType = GL_UNSIGNED_BYTE;
            break;
        case TextureGPUFormat::TextureGPUFormat_RGB5_A1:
            internalFormat = GL_RGB5_A1;
            srcFormat = GL_RGBA;
            srcType = GL_UNSIGNED_BYTE;
            break;
        case TextureGPUFormat::TextureGPUFormat_RGBA8:
        default:
            internalFormat = GL_RGBA8;
            srcFormat = GL_RGBA;
            srcType = GL_UNSIGNED_BYTE;
            break;
    }

    GL_CHECK(glTexImage2D(
        GL_TEXTURE_2D, 0, internalFormat, width, height, 0, srcFormat, srcType, nullptr));
    // Keep 1x classic RGBA8 gump/UI FBOs crisp via nearest-neighbor on Retina (no
    // blurry bilinear smear), while HDR RGBA16F scene/lightmap FBOs use GL_LINEAR.
    const GLint fboFilter =
        (colorFormat == TextureGPUFormat::TextureGPUFormat_RGBA16F) ? GL_LINEAR : GL_NEAREST;
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, fboFilter));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, fboFilter));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));

    GL_CHECK(glGenFramebuffers(1, &handle));
    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, handle));
    GL_CHECK(
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0));

    if (withDepthStencil)
    {
        GLuint depthRbo = 0;
        GL_CHECK(glGenRenderbuffers(1, &depthRbo));
        GL_CHECK(glBindRenderbuffer(GL_RENDERBUFFER, depthRbo));
        GL_CHECK(glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height));
        GL_CHECK(glFramebufferRenderbuffer(
            GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depthRbo));
        rbo = depthRbo;
    }

    frame_buffer_t fb = {};
    const GLenum fbStatus = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (fbStatus == GL_FRAMEBUFFER_COMPLETE)
    {
        fb.texture = texture;
        fb.handle = handle;
        fb.depthStencilRbo = rbo;
    }
    else
    {
        Error(
            Renderer,
            "Render_CreateFrameBuffer failed: status=0x%04x (%ux%u fmt=%u depthStencil=%d)",
            (unsigned int)fbStatus,
            width,
            height,
            (unsigned int)colorFormat,
            withDepthStencil ? 1 : 0);
        if (rbo != RENDER_RENDERBUFFER_INVALID && rbo != 0)
        {
            GL_CHECK(glDeleteRenderbuffers(1, &rbo));
        }
        GL_CHECK(glDeleteFramebuffers(1, &handle));
        GL_CHECK(glDeleteTextures(1, &texture));
    }

    if (withDepthStencil)
    {
        GL_CHECK(glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)savedRbo));
    }
    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)savedFb));
    GL_CHECK(glBindTexture(GL_TEXTURE_2D, (GLuint)savedTex));
    return fb;
}

frame_buffer_t Render_CreateFrameBuffer(uint32_t width, uint32_t height)
{
    return Render_CreateFrameBuffer(width, height, TextureGPUFormat::TextureGPUFormat_RGBA8, false);
}

bool Render_DestroyFrameBuffer(frame_buffer_t fb)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        if (g_render.shutdown)
        {
            return false;
        }
        const bool validTex = fb.texture != RENDER_TEXTUREHANDLE_INVALID;
        const bool validFb = fb.handle != RENDER_FRAMEBUFFER_INVALID;
        if (g_renderCmdList != nullptr)
        {
            if (validFb && g_renderCmdList->state.framebuffer.handle == fb.handle)
            {
                g_renderCmdList->state.framebuffer = frame_buffer_t{};
            }
            if (validTex && g_renderCmdList->state.texture.texture == fb.texture)
            {
                g_renderCmdList->state.texture.texture = RENDER_TEXTUREHANDLE_INVALID;
            }
        }
        return RenderGPUDevice_DestroyFrameBuffer(fb);
    }
#endif
    if (g_render.shutdown || g_render.context == nullptr)
    {
        return false; // GL context is gone, GL resource release is irrelevant
    }
    const bool validTex = fb.texture != RENDER_TEXTUREHANDLE_INVALID;
    const bool validFb = fb.handle != RENDER_FRAMEBUFFER_INVALID;
    assert(validFb);
    assert(validTex);
    if (g_renderCmdList != nullptr)
    {
        if (validFb && g_renderCmdList->state.framebuffer.handle == fb.handle)
        {
            g_renderCmdList->state.framebuffer = frame_buffer_t{};
        }
        if (validTex && g_renderCmdList->state.texture.texture == fb.texture)
        {
            g_renderCmdList->state.texture.texture = RENDER_TEXTUREHANDLE_INVALID;
        }
    }
    if (fb.depthStencilRbo != RENDER_RENDERBUFFER_INVALID && fb.depthStencilRbo != 0)
    {
        GL_CHECK(glDeleteRenderbuffers(1, &fb.depthStencilRbo));
    }
    if (validTex)
    {
        GL_CHECK(glDeleteTextures(1, &fb.texture));
    }

    if (validFb)
    {
        GL_CHECK(glDeleteFramebuffers(1, &fb.handle));
    }

    return validTex && validFb;
}

bool Render_DestroyTexture(texture_handle_t texture)
{
    if (g_render.shutdown)
    {
        return false;
    }
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return RenderGPUDevice_DestroyTexture(texture);
    }
#endif
    assert(texture != RENDER_TEXTUREHANDLE_INVALID);
    if (texture != RENDER_TEXTUREHANDLE_INVALID)
    {
        GL_CHECK(glDeleteTextures(1, &texture));
        return true;
    }

    return false;
}

// Doubles the command list storage until it can hold requiredSize bytes,
// preserving the already recorded commands. Returns false on allocation
// failure. cmdList->allocated owns the buffer once grown.
static bool Render_GrowCmdList(RenderCmdList *cmdList, uint32_t requiredSize)
{
    uint32_t newSize = cmdList->size;
    while (newSize < requiredSize)
    {
        newSize *= 2;
    }

    void *newData = malloc(newSize);
    if (newData == nullptr)
    {
        return false;
    }

    const uint32_t usedSize = cmdList->size - cmdList->remainingSize;
    memcpy(newData, cmdList->data, usedSize);

    if (cmdList->allocated != nullptr)
    {
        free(cmdList->allocated);
    }

    cmdList->allocated = newData;
    cmdList->data = (char *)newData;
    cmdList->size = newSize;
    cmdList->remainingSize = newSize - usedSize;
    return true;
}

bool Render_AppendCmd(RenderCmdList *cmdList, const void *cmd, uint32_t cmdSize)
{
    assert(cmdList);
    assert(cmd);
    assert(cmdSize);

    if (cmdList->remainingSize < cmdSize && !Render_GrowCmdList(cmdList, cmdSize))
    {
        Error(
            Renderer, "%s render cmd list capacity reached. skipping render cmd %p", __FUNCTION__, cmd);
        return false;
    }

    memcpy(cmdList->data + cmdList->size - cmdList->remainingSize, cmd, cmdSize);
    cmdList->remainingSize -= cmdSize;
    return true;
}

bool Render_AppendCmdType(
    RenderCmdList *cmdList, RenderCommandType type, const void *cmd, uint32_t cmdSize)
{
#if defined(USE_GL3) || defined(USE_GLES)
    // give the quad batcher a chance to flush before a state change is applied
    if (cmdList->immediateMode)
    {
        RenderBatch_OnCommand(&cmdList->state, type, cmd);
    }
#endif
    static_assert(sizeof(type) == sizeof(uint8_t), "command type id is assumed to be byte sized");
    if (cmdList->remainingSize < sizeof(type) + cmdSize &&
        !Render_GrowCmdList(cmdList, sizeof(type) + cmdSize))
    {
        Error(
            Renderer, "%s render cmd list capacity reached. skipping render cmd %p", __FUNCTION__, cmd);
        return false;
    }

    auto *ptr = cmdList->data + cmdList->size - cmdList->remainingSize;
    *ptr = (uint8_t)type;
    ptr++;

    memcpy(ptr, cmd, cmdSize);
    cmdList->remainingSize -= sizeof(type) + cmdSize;
    return true;
}

RenderState Render_DefaultState()
{
    RenderState state{};
    state.pixelScale = Render_GetDefaultPixelScale();
    return state;
}


// ---------------------------------------------------------------------------
// Land texture array (Phase B of the world batching work)
//
// Land texmaps are uniform 44x44 RGB5_A1 sprites with NEAREST filtering and
// no mipmaps, which makes them ideal for a GL_TEXTURE_2D_ARRAY: one layer per
// land tile, copied GPU->GPU from the per-tile textures on first use, so all
// land tiles can be drawn merged into a handful of calls.
// ---------------------------------------------------------------------------

static const int ART_ARRAY_LAYER_SIZE = 256; // sprites up to 256x256 fit
#if !defined(XUO_EMSC) && !defined(XUO_GLES_DESKTOP) && !defined(XUO_GL_RUNTIME)
static const int ART_ARRAY_INITIAL_LAYERS = 1024;
#endif
static const int ART_ARRAY_MAX_LAYERS = 4096;

static uint32_t s_artArrayTexture = 0;
static int s_artArrayCap = 0;
static int s_artArrayUsed = 0;
static bool s_artArrayDisabled = false; // set when the GL limits are hit

// XUO_ART_ARRAY_OFF=1 disables the shared array entirely (every sprite and
// land tile draws from its individual texture): the kill switch for
// isolating array-related artifacts
static bool art_array_off_by_env()
{
    static const bool off = getenv("XUO_ART_ARRAY_OFF") != nullptr;
    return off;
}

// layers of destroyed sprites: the texture GC (3s unused -> DestroySprite ->
// CRenderTexture::Clear) releases them here so re-visited areas re-place into dead
// layers instead of growing forever; only the owning sprite can reference a
// layer, and it releases before any other sprite can be handed it, so a
// reused layer can never be sampled through a stale reference
static int s_artArrayFree[ART_ARRAY_MAX_LAYERS];
static int s_artArrayFreeCount = 0;

// function-local static (NOT a file-scope const): on wasm the env var is set
// inside main(), which runs after all namespace-scope initializers - a file
// static would silently read the pre-main environment and never enable
static bool artarray_log_enabled()
{
    static const bool enabled = getenv("XUO_ART_ARRAY_LOG") != nullptr;
    return enabled;
}

void Render_ArtArrayRelease(int layer)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        RenderGPUDevice_ArtArrayRelease(layer);
        return;
    }
#endif
    if (layer < 0 || layer >= s_artArrayUsed)
    {
        return;
    }
    if (s_artArrayFreeCount < (int)countof(s_artArrayFree))
    {
        s_artArrayFree[s_artArrayFreeCount++] = layer;
        if (artarray_log_enabled())
        {
            fprintf(stderr, "[artarray] release layer=%d free=%d used=%d\n", layer, s_artArrayFreeCount, s_artArrayUsed);
        }
    }
}

texture_handle_t Render_ArtArrayTexture()
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return RenderGPUDevice_ArtArrayTexture();
    }
#endif
    return s_artArrayTexture;
}

#if defined(XUO_EMSC) || defined(XUO_GLES_DESKTOP) || defined(XUO_GL_RUNTIME)
// The ES-capable builds cannot take glCopyImageSubData for granted: it is
// ES 3.2 core, and the common ES 3.1 drivers (Mali/Panfrost among them) either
// do not resolve it or return a stub that only raises GL_INVALID_ENUM. On a
// release build that error is never checked, so every array layer would stay
// empty and all array-placed draws (land tiles, world statics) would sample
// alpha 0 and be discarded - invisible world content while the UI (which is
// not array-placed) keeps rendering. Emulate the two uses below (2D -> array
// layer, and array grow) with a framebuffer attach + copyTexSubImage, which is
// ES 3.0 core. Dispatch is at run time, see art_array_copy_subimage().
// Framebuffer and texture bindings are saved and restored around the copies:
// the callers rely on a successful copy being side-effect free.
#if !defined(XUO_GLES_DESKTOP) && !defined(XUO_GL_RUNTIME)
// web build: the prototypes come from the glcorearb package via gfx.h, and
// the SDL loader table macros expand the calls to resolved pointers
#endif
static bool webgl_CopyImageSubData(
    uint32_t srcName, GLenum srcTarget, int srcLevel, int srcX, int srcY, int srcZ,
    uint32_t dstName, GLenum dstTarget, int dstLevel, int dstX, int dstY, int dstZ,
    int width, int height, int depth)
{
    bool complete = true;
    GLint savedFbo = 0;
    GL_CHECK(glGetIntegerv(GL_FRAMEBUFFER_BINDING, &savedFbo));
    GLint savedActive = GL_TEXTURE0;
    GL_CHECK(glGetIntegerv(GL_ACTIVE_TEXTURE, &savedActive));
    const GLenum dstBindTarget =
        (dstTarget == GL_TEXTURE_2D) ? GL_TEXTURE_2D : GL_TEXTURE_2D_ARRAY;
    const GLint dstBindingEnum =
        (dstBindTarget == GL_TEXTURE_2D) ? GL_TEXTURE_BINDING_2D : GL_TEXTURE_BINDING_2D_ARRAY;

    GL_CHECK(glActiveTexture(GL_TEXTURE0));
    GLint savedTex = 0;
    GL_CHECK(glGetIntegerv(dstBindingEnum, &savedTex));

    GLuint fbo = 0;
    GL_CHECK(glGenFramebuffers(1, &fbo));
    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, fbo));
    GL_CHECK(glBindTexture(dstBindTarget, dstName));
    for (int i = 0; i < depth; ++i)
    {
        if (srcTarget == GL_TEXTURE_2D)
        {
            GL_CHECK(glFramebufferTexture2D(
                GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, srcName, srcLevel));
        }
        else
        {
            GL_CHECK(glFramebufferTextureLayer(
                GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, srcName, srcLevel, srcZ + i));
        }
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        {
            // the driver refused the attach (format not renderable, ...):
            // report it so the caller can fall back to individual textures
            // instead of leaving the layer empty and the sprite invisible
            complete = false;
            continue;
        }
        if (dstTarget == GL_TEXTURE_2D)
        {
            GL_CHECK(glCopyTexSubImage2D(
                GL_TEXTURE_2D, dstLevel, dstX, dstY, srcX, srcY, width, height));
        }
        else
        {
            GL_CHECK(glCopyTexSubImage3D(
                GL_TEXTURE_2D_ARRAY, dstLevel, dstX, dstY, dstZ + i, srcX, srcY, width, height));
        }
    }
    GL_CHECK(glDeleteFramebuffers(1, &fbo));

    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, savedFbo));
    GL_CHECK(glBindTexture(dstBindTarget, savedTex));
    GL_CHECK(glActiveTexture(savedActive));
    return complete;
}

// initialize every layer of the array through an FBO clear. WebGL2 textures
// allocated with null data are UNINITIALIZED, and the first copyTexSubImage
// into any layer then forces the browser to zero-fill the WHOLE level
// ("forcing the browser to clear it. This may be slow" / "incurring lazy
// initialization") - a multi-hundred-MB stall on real drivers at the worst
// possible moment (the first world draws, on the GL thread). Clearing each
// layer once here marks the texture initialized per the WebGL2
// lazy-initialization rules, so the copy emulation never triggers it, and
// the backing store is committed through small explicit clears instead of
// one driver-surprise allocation (SwiftShader serves lazily-backed zero
// pages, so this cost only shows on real GPUs).
static void webgl_ArtArrayInitLayers(uint32_t texture, int layers)
{
    if (texture == 0 || layers <= 0)
    {
        return;
    }
    GLint savedFbo = 0;
    GL_CHECK(glGetIntegerv(GL_FRAMEBUFFER_BINDING, &savedFbo));
    GLint savedActive = GL_TEXTURE0;
    GL_CHECK(glGetIntegerv(GL_ACTIVE_TEXTURE, &savedActive));
    GLfloat savedClear[4] = {0, 0, 0, 0};
    GL_CHECK(glGetFloatv(GL_COLOR_CLEAR_VALUE, savedClear));
    GLboolean savedMask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
    GL_CHECK(glGetBooleanv(GL_COLOR_WRITEMASK, savedMask));
    const GLboolean savedScissor = glIsEnabled(GL_SCISSOR_TEST);
    GL_CHECK(glDisable(GL_SCISSOR_TEST));
    GL_CHECK(glClearColor(0.0f, 0.0f, 0.0f, 0.0f));
    GL_CHECK(glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE));

    GLuint fbo = 0;
    GL_CHECK(glGenFramebuffers(1, &fbo));
    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, fbo));
    for (int layer = 0; layer < layers; ++layer)
    {
        GL_CHECK(glFramebufferTextureLayer(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, texture, 0, layer));
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        {
            continue;
        }
        GL_CHECK(glClear(GL_COLOR_BUFFER_BIT));
    }
    GL_CHECK(glDeleteFramebuffers(1, &fbo));

    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, savedFbo));
    GL_CHECK(glColorMask(savedMask[0], savedMask[1], savedMask[2], savedMask[3]));
    GL_CHECK(glClearColor(savedClear[0], savedClear[1], savedClear[2], savedClear[3]));
    if (savedScissor)
    {
        GL_CHECK(glEnable(GL_SCISSOR_TEST));
    }
    GL_CHECK(glActiveTexture(savedActive));
}

// WebGL2 reports texture allocation failures only through glGetError (GL_CHECK
// is compiled out in release): a dead array would leave every sprite and land
// tile unrendered (black world) while the client keeps running, so callers
// fall back to individual textures instead
static bool webgl_ArtArrayAllocOk()
{
    glGetError(); // flush any STALE pending error (release builds consume no
                  // errors anywhere else): only this alloc's result must count,
                  // an unrelated old error would permanently kill the array
    return glGetError() == GL_NO_ERROR;
}
#if defined(XUO_EMSC)
// the web build has no real glCopyImageSubData at all: route every call site
// through the emulation unconditionally
#ifdef glCopyImageSubData
#undef glCopyImageSubData
#endif
#define glCopyImageSubData webgl_CopyImageSubData
#endif // XUO_EMSC
#endif // ES-capable builds

#if defined(XUO_EMSC)
static bool art_array_copy_subimage(
    uint32_t srcName, GLenum srcTarget, int srcLevel, int srcX, int srcY, int srcZ,
    uint32_t dstName, GLenum dstTarget, int dstLevel, int dstX, int dstY, int dstZ,
    int width, int height, int depth)
{
    return webgl_CopyImageSubData(
        srcName, srcTarget, srcLevel, srcX, srcY, srcZ,
        dstName, dstTarget, dstLevel, dstX, dstY, dstZ, width, height, depth);
}
#else
// True when this context actually implements glCopyImageSubData. The version
// is the only reliable signal: driver resolution functions (eglGetProcAddress
// and friends) are allowed to hand out non-NULL stubs for unsupported entry
// points, and release builds never check GL errors.
static bool art_array_has_real_copy()
{
    static const bool has = []
    {
        const glctx_caps *caps = glctx_caps_get();
        if (caps->is_es)
        {
            return caps->version_major > 3 ||
                   (caps->version_major == 3 && caps->version_minor >= 2);
        }
        return caps->version_major > 4 ||
               (caps->version_major == 4 && caps->version_minor >= 3);
    }();
    return has;
}

// An escape hatch to exercise the emulation on a driver that has the real
// function (reproducing an ES 3.1 device on a desktop machine).
static bool art_array_force_emulation()
{
    static const bool force = getenv("XUO_ART_ARRAY_EMULATE") != nullptr;
    return force;
}

static bool art_array_copy_subimage(
    uint32_t srcName, GLenum srcTarget, int srcLevel, int srcX, int srcY, int srcZ,
    uint32_t dstName, GLenum dstTarget, int dstLevel, int dstX, int dstY, int dstZ,
    int width, int height, int depth)
{
    if (art_array_has_real_copy() && !art_array_force_emulation())
    {
        glCopyImageSubData(
            srcName, srcTarget, srcLevel, srcX, srcY, srcZ,
            dstName, dstTarget, dstLevel, dstX, dstY, dstZ, width, height, depth);
        return true;
    }
#if defined(XUO_EMSC) || defined(XUO_GLES_DESKTOP) || defined(XUO_GL_RUNTIME)
    return webgl_CopyImageSubData(
        srcName, srcTarget, srcLevel, srcX, srcY, srcZ,
        dstName, dstTarget, dstLevel, dstX, dstY, dstZ, width, height, depth);
#else
    // desktop-only build without glCopyImageSubData (pre-4.3 context): no
    // emulation compiled in - the caller falls back to individual textures
    return false;
#endif
}
#endif

// copies srcTexture (w x h) into a fresh layer of the shared art array and
// returns the uv scale to use for it (uv = size / ART_ARRAY_LAYER_SIZE);
// returns layer < 0 when the sprite cannot be placed (too big / limits hit)
RenderArrayPlacement Render_ArtArrayPlace(texture_handle_t srcTexture, uint32_t width, uint32_t height)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return RenderGPUDevice_ArtArrayPlace(srcTexture, width, height);
    }
#endif
    RenderArrayPlacement place = {};
    place.layer = -1;
    place.texture = srcTexture;
    place.u = 1.0f;
    place.v = 1.0f;

    if (s_artArrayDisabled || art_array_off_by_env() || g_render.shutdown ||
        width == 0 || height == 0)
    {
        return place;
    }

    // the source name must still be a live texture object: the streaming layer
    // hot-swaps sprites (DestroySprite -> CRenderTexture::Clear -> delete) while
    // the game runs, and a recycled/zero name here makes glCopyImageSubData
    // read an incomplete or foreign source. A non-texture name is
    // GL_INVALID_OPERATION, so leave the sprite on its own texture path
    if (srcTexture == RENDER_TEXTUREHANDLE_INVALID || !glIsTexture(srcTexture))
    {
        return place;
    }

    if (width > ART_ARRAY_LAYER_SIZE || height > ART_ARRAY_LAYER_SIZE)
    {
        return place; // oversized sprite: keep the individual texture
    }

    if (s_artArrayTexture == 0)
    {
        GLint maxLayers = 1024;
        GL_CHECK(glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &maxLayers));
#if defined(XUO_EMSC) || defined(XUO_GLES_DESKTOP) || defined(XUO_GL_RUNTIME)
        // a real driver must commit the array's backing store up front:
        // 1024 layers of 256x256 RGBA8 is ~128MB at the FIRST world draw -
        // more than an ES device (Mali-class iGPU) wants to commit in one
        // go, and a failed allocation leaves an incomplete texture that
        // samples alpha 0 (invisible world, no crash, release builds never
        // see the error). Start small and let the grow path scale on demand.
        // XUO_ART_ARRAY_LAYERS=<n>: test knob - start the array tiny so the
        // mid-frame grow path (retire + re-key) is exercised on demand
        int initialLayers = 256;
        const char *layers = getenv("XUO_ART_ARRAY_LAYERS");
        if (layers != nullptr)
        {
            initialLayers = atoi(layers);
        }
#else
        const int initialLayers = ART_ARRAY_INITIAL_LAYERS;
#endif
        s_artArrayCap =
            (initialLayers < maxLayers) ? initialLayers : maxLayers;
        if (s_artArrayCap < 1)
        {
            s_artArrayDisabled = true;
            return place;
        }

        // build the array on unit 1 and leave it bound there (unit 0 is the
        // sampler2D path); creating it on unit 0 would leave the array name
        // bound to GL_TEXTURE_2D, and glBindTexture(GL_TEXTURE_2D, name) with
        // an array name is GL_INVALID_OPERATION (non-gen name)
        GL_CHECK(glGenTextures(1, &s_artArrayTexture));
        GL_CHECK(glActiveTexture(GL_TEXTURE1));
        GL_CHECK(glBindTexture(GL_TEXTURE_2D_ARRAY, s_artArrayTexture));
        GL_CHECK(glTexImage3D(
            GL_TEXTURE_2D_ARRAY, 0, GL_RGB5_A1, ART_ARRAY_LAYER_SIZE, ART_ARRAY_LAYER_SIZE,
            s_artArrayCap, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
#if defined(XUO_EMSC) || defined(XUO_GLES_DESKTOP) || defined(XUO_GL_RUNTIME)
        if (!webgl_ArtArrayAllocOk())
        {
            GL_CHECK(glDeleteTextures(1, &s_artArrayTexture));
            s_artArrayTexture = 0;
            s_artArrayDisabled = true;
            Warning(
                Renderer,
                "art texture array allocation failed, sprites fall back to individual textures");
            return place;
        }
        webgl_ArtArrayInitLayers(s_artArrayTexture, s_artArrayCap);
#endif
        GL_CHECK(glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
        GL_CHECK(glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
        GL_CHECK(glActiveTexture(GL_TEXTURE0));
        RenderState_NotifyArrayUnit1Bound(s_artArrayTexture);
    }

    if (s_artArrayFreeCount == 0 && s_artArrayUsed >= s_artArrayCap)
    {
        // flush any pending batch keyed on the outgoing array BEFORE this
        // function touches anything: the batch's layer indices are identical
        // in the grown array (the copy below preserves layer order), so
        // drawing it now against the current array is correct - letting the
        // batch straddle the swap would bind a retired texture name as a
        // GL_TEXTURE_2D (invalid) and lose every quad in it
        if (g_renderCmdList != nullptr && g_renderCmdList->immediateMode)
        {
            RenderBatch_Flush(&g_renderCmdList->state);
        }

        // grow the array (up to the GL limit) by recreating and copying
        if (s_artArrayCap >= ART_ARRAY_MAX_LAYERS)
        {
            // array full: this sprite keeps its individual texture (and the
            // batcher keys it separately); already-placed sprites stay merged
            static bool warnedFull = false;
            if (!warnedFull)
            {
                warnedFull = true;
                Warning(
                    Renderer,
                    "art texture array is full, new sprites fall back to individual textures");
            }
            return place;
        }

        const int newCap = s_artArrayCap * 2;
        uint32_t newArray = 0;
        // same rule as creation: build (and keep) the array on unit 1 only
        GL_CHECK(glGenTextures(1, &newArray));
        GL_CHECK(glActiveTexture(GL_TEXTURE1));
        GL_CHECK(glBindTexture(GL_TEXTURE_2D_ARRAY, newArray));
        GL_CHECK(glTexImage3D(
            GL_TEXTURE_2D_ARRAY, 0, GL_RGB5_A1, ART_ARRAY_LAYER_SIZE, ART_ARRAY_LAYER_SIZE,
            newCap, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
#if defined(XUO_EMSC) || defined(XUO_GLES_DESKTOP) || defined(XUO_GL_RUNTIME)
        if (!webgl_ArtArrayAllocOk())
        {
            // keep the old array: already-placed sprites stay merged, only
            // the overflow falls back to individual textures
            GL_CHECK(glDeleteTextures(1, &newArray));
            GL_CHECK(glActiveTexture(GL_TEXTURE0));
            s_artArrayDisabled = true;
            Warning(
                Renderer,
                "art texture array grow failed (%d layers), new sprites fall back to individual textures",
                newCap);
            return place;
        }
        webgl_ArtArrayInitLayers(newArray, newCap);
#endif
        GL_CHECK(glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
        GL_CHECK(glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
        if (!art_array_copy_subimage(
                s_artArrayTexture, GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0,
                newArray, GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, ART_ARRAY_LAYER_SIZE,
                ART_ARRAY_LAYER_SIZE, s_artArrayUsed))
        {
            // keep the old array: already-placed sprites stay valid, new ones
            // fall back to individual textures
            GL_CHECK(glDeleteTextures(1, &newArray));
            GL_CHECK(glActiveTexture(GL_TEXTURE0));
            Warning(
                Renderer,
                "art texture array grow copy failed, new sprites fall back to individual textures");
            return place;
        }

        // the old version stays alive until the frame boundary (see
        // s_artArrayRetired): batches and recorded commands may still
        // reference its name
        s_artArrayRetired.push_back(s_artArrayTexture);
        s_artArrayTexture = newArray;
        s_artArrayCap = newCap;
        if (artarray_log_enabled())
        {
            fprintf(stderr, "[artarray] grow cap=%d used=%d\n", s_artArrayCap, s_artArrayUsed);
        }

        GL_CHECK(glActiveTexture(GL_TEXTURE0));
        RenderState_NotifyArrayUnit1Bound(s_artArrayTexture);
    }

    // prefer a layer freed by a destroyed sprite: steady state stays at the
    // working-set size instead of growing with the session
    int layer;
    bool reused;
    if (s_artArrayFreeCount > 0)
    {
        layer = s_artArrayFree[--s_artArrayFreeCount];
        reused = true;
    }
    else
    {
        layer = s_artArrayUsed++;
        reused = false;
    }
    if (artarray_log_enabled())
    {
        fprintf(
            stderr,
            "[artarray] place layer=%d (%s) tex=%u %ux%u free=%d used=%d\n",
            layer,
            reused ? "reused" : "new",
            srcTexture,
            width,
            height,
            s_artArrayFreeCount,
            s_artArrayUsed);
    }
    if (!art_array_copy_subimage(
            srcTexture, GL_TEXTURE_2D, 0, 0, 0, 0,
            s_artArrayTexture, GL_TEXTURE_2D_ARRAY, 0, 0, 0, layer, width, height, 1))
    {
        // the driver refused the copy (attach not renderable, ...): a placed
        // sprite with an empty layer samples alpha 0 and is discarded by the
        // alpha test - invisible content. Disable the array for good and draw
        // this sprite from its individual texture instead.
        s_artArrayDisabled = true;
        Warning(
            Renderer,
            "art texture array copy failed, sprites fall back to individual textures");
        s_artArrayFree[s_artArrayFreeCount++] = layer;
        return place; // layer stays -1: the individual-texture path
    }
    // MOD-010: clear a 1-texel transparent border around (width, height) on new and
    // recycled layers so silhouette rim-lighting neighbor taps in uTexArray never
    // read uninitialized VRAM or stale pixels from previously freed larger sprites.
    if (width < (uint32_t)ART_ARRAY_LAYER_SIZE || height < (uint32_t)ART_ARRAY_LAYER_SIZE)
    {
        static const uint32_t s_zeroBorder[ART_ARRAY_LAYER_SIZE] = {};
        const GLsizei borderW =
            (width < (uint32_t)ART_ARRAY_LAYER_SIZE) ? GLsizei(width + 1u) : GLsizei(ART_ARRAY_LAYER_SIZE);
        const GLsizei borderH =
            (height < (uint32_t)ART_ARRAY_LAYER_SIZE) ? GLsizei(height + 1u) : GLsizei(ART_ARRAY_LAYER_SIZE);
        GL_CHECK(glActiveTexture(GL_TEXTURE1));
        GL_CHECK(glBindTexture(GL_TEXTURE_2D_ARRAY, s_artArrayTexture));
        if (width < (uint32_t)ART_ARRAY_LAYER_SIZE)
        {
            GL_CHECK(glTexSubImage3D(
                GL_TEXTURE_2D_ARRAY, 0, GLint(width), 0, layer, 1, borderH, 1, GL_RGBA,
                GL_UNSIGNED_BYTE, s_zeroBorder));
        }
        if (height < (uint32_t)ART_ARRAY_LAYER_SIZE)
        {
            GL_CHECK(glTexSubImage3D(
                GL_TEXTURE_2D_ARRAY, 0, 0, GLint(height), layer, borderW, 1, 1, GL_RGBA,
                GL_UNSIGNED_BYTE, s_zeroBorder));
        }
        GL_CHECK(glActiveTexture(GL_TEXTURE0));
        RenderState_NotifyArrayUnit1Bound(s_artArrayTexture);
    }
    place.layer = layer;
    place.texture = s_artArrayTexture;
    place.u = float(width) / float(ART_ARRAY_LAYER_SIZE);
    place.v = float(height) / float(ART_ARRAY_LAYER_SIZE);
    return place;
}

// ---------------------------------------------------------------------------
// Phase 4 / MOD-031 (ADR-003): Strictly 3-Array Fixed-Capacity Tiered LRU
// HD Texture Array Buckets (128^2, 256^2, 512^2)
//
// Invariants enforced:
// 1. Strictly 3 paired arrays ONLY (unit 1 albedo, unit 2 _n, unit 3 _e) — NO 4th _orm array.
// 2. Lazy-allocated per tier on first HD upload (0 MB HD overhead on Classic/1x sessions).
// 3. GL 4.1 allocation cascade: glTexStorage3D if non-null, else per-mip glCompressedTexImage3D
//    / glTexImage3D. ZERO webgl_CopyImageSubData grow-copy, ZERO glGenerateMipmap on BC3.
// 4. Owner back-pointer + generation invalidation on eviction (resets ArrayLayer = -1).
// 5. Same-frame eviction pinning (never evicts slots used in currentFrameId; falls back to
//    standalone 2D texture on single-frame overflow).
// 6. Clean destroy-before-allocate on Tier A <-> Tier B mode switch.
// ---------------------------------------------------------------------------

struct HDTierGpuBucket
{
    bool allocated = false;
    bool failed = false;
    bool compressed = true;
    uint32_t bucketSize = 0;
    uint32_t mipLevels = 1;
    uint32_t layers = 0;
    texture_handle_t arrays[HDArrayChannel_Count] = {
        RENDER_TEXTUREHANDLE_INVALID,
        RENDER_TEXTUREHANDLE_INVALID,
        RENDER_TEXTUREHANDLE_INVALID,
    };
    uint32_t internalFormats[HDArrayChannel_Count] = { 0u, 0u, 0u };
    uint64_t allocatedVramBytes = 0;
    HDArrayLruTier lru;
};

struct HDArraySystemState
{
    HDArrayBudgetMode mode = HDArrayBudgetMode_TierA_Compressed;
    bool modeEnvChecked = false;
    uint32_t maxArrayLayers = 2048;
    uint64_t currentFrameId = 1;
    HDTierGpuBucket buckets[HDArrayTier_Count];
    uint64_t trackedArrayVramBytes = 0;
    uint64_t trackedStandaloneVramBytes = 0;
    uint64_t standaloneFallbacks = 0;
};

static HDArraySystemState s_hdArray;

static const char *HDArray_ModeName(HDArrayBudgetMode mode)
{
    switch (mode)
    {
        case HDArrayBudgetMode_TierA_Compressed:
            return "TierA_Compressed";
        case HDArrayBudgetMode_TierB_Compressed:
            return "TierB_Compressed";
        case HDArrayBudgetMode_TierA_RGBA8Fallback:
            return "TierA_RGBA8Fallback";
        default:
            return "Unknown";
    }
}

static bool HDArray_HasTexStorage3D()
{
#if defined(USE_GLES) || defined(XUO_GLES_DESKTOP) || defined(XUO_GL_RUNTIME)
    return _xuo_glTexStorage3D != nullptr;
#elif defined(USE_GL3W)
    return glTexStorage3D != nullptr;
#else
    return false;
#endif
}

static void HDArray_ApplyEnvModeIfUnset()
{
    if (s_hdArray.modeEnvChecked)
    {
        return;
    }
    s_hdArray.modeEnvChecked = true;
    const char *envMode = getenv("XUO_HD_ARRAY_MODE");
    if (envMode == nullptr || envMode[0] == '\0')
    {
        return;
    }
    if (strcmp(envMode, "tier_b") == 0 || strcmp(envMode, "tierb") == 0)
    {
        s_hdArray.mode = HDArrayBudgetMode_TierB_Compressed;
    }
    else if (strcmp(envMode, "rgba8") == 0 || strcmp(envMode, "fallback") == 0)
    {
        s_hdArray.mode = HDArrayBudgetMode_TierA_RGBA8Fallback;
    }
    else if (strcmp(envMode, "tier_a") == 0 || strcmp(envMode, "tiera") == 0)
    {
        s_hdArray.mode = HDArrayBudgetMode_TierA_Compressed;
    }
}

static void HDArray_OnOwnerEvict(void *owner, int8_t tier, int layer, uint32_t generation)
{
    (void)tier;
    (void)layer;
    (void)generation;
    auto *tex = static_cast<CRenderTexture *>(owner);
    if (tex != nullptr)
    {
        tex->InvalidateHDArraySlot();
    }
}

static void Render_HDArrayInitCaps()
{
    HDArray_ApplyEnvModeIfUnset();
    GLint maxLayers = 2048;
    if (glctx_caps_get()->has_sampler_array)
    {
        GL_CHECK(glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &maxLayers));
    }
    s_hdArray.maxArrayLayers = (maxLayers > 0) ? uint32_t(maxLayers) : 0u;
    s_hdArray.currentFrameId = 1;

    if (artarray_log_enabled())
    {
        const HDArrayBudgetPlan tierA =
            HDArray_BuildBudgetPlan(HDArrayBudgetMode_TierA_Compressed, s_hdArray.maxArrayLayers);
        const HDArrayBudgetPlan tierB =
            HDArray_BuildBudgetPlan(HDArrayBudgetMode_TierB_Compressed, s_hdArray.maxArrayLayers);
        const HDArrayBudgetPlan rgba8 =
            HDArray_BuildBudgetPlan(HDArrayBudgetMode_TierA_RGBA8Fallback, s_hdArray.maxArrayLayers);
        fprintf(
            stderr,
            "[artarray] hd-buckets ready mode=%s maxLayers=%u allocatedTiers=0 hdVram=0B (lazy) "
            "plans: TierA_BC3=%.1fMB(base)/%.1fMB(mipped) TierB_BC3=%.1fMB(mipped) "
            "RGBA8=%.1fMB(base) hardCap=%.1fMB\n",
            HDArray_ModeName(s_hdArray.mode),
            (unsigned int)s_hdArray.maxArrayLayers,
            double(tierA.totalBaseBytesAll3Arrays) / 1000000.0,
            double(tierA.totalMippedBytesAll3Arrays) / 1000000.0,
            double(tierB.totalMippedBytesAll3Arrays) / 1000000.0,
            double(rgba8.totalBaseBytesAll3Arrays) / 1000000.0,
            double(HD_ARRAY_TIER_A_VRAM_CAP_BYTES) / 1000000.0);
    }
}

static void Render_HDArrayOnEndFrame()
{
    s_hdArray.currentFrameId++;
}

static bool HDArray_AllocateTier(
    int8_t tier, bool wantCompressed, const uint32_t desiredFormats[HDArrayChannel_Count])
{
    if (tier < 0 || tier >= HDArrayTier_Count || g_render.shutdown ||
        !glctx_caps_get()->has_sampler_array || s_hdArray.maxArrayLayers == 0u)
    {
        return false;
    }

    HDArray_ApplyEnvModeIfUnset();
    // Honor explicit RGBA8 fallback mode (XUO_HD_ARRAY_MODE=rgba8): never silently
    // allocate compressed BC3 arrays when RGBA8 fallback was explicitly selected.
    if (s_hdArray.mode == HDArrayBudgetMode_TierA_RGBA8Fallback && wantCompressed)
    {
        return false;
    }

    uint32_t resolvedFormats[HDArrayChannel_Count] = { GL_RGBA8, GL_RGBA8, GL_RGBA8 };
    if (wantCompressed)
    {
        for (int ch = 0; ch < HDArrayChannel_Count; ++ch)
        {
            resolvedFormats[ch] =
                (desiredFormats[ch] != 0u) ? desiredFormats[ch] : uint32_t(GL_COMPRESSED_RGBA_S3TC_DXT5_EXT);
        }
    }

    HDTierGpuBucket &bucket = s_hdArray.buckets[tier];
    if (bucket.allocated)
    {
        if (bucket.compressed != wantCompressed)
        {
            return false;
        }
        for (int ch = 0; ch < HDArrayChannel_Count; ++ch)
        {
            if (bucket.internalFormats[ch] != resolvedFormats[ch])
            {
                return false;
            }
        }
        return true;
    }
    if (bucket.failed)
    {
        return false;
    }

    const HDArrayBudgetMode effectiveMode =
        wantCompressed ? ((s_hdArray.mode == HDArrayBudgetMode_TierB_Compressed)
                              ? HDArrayBudgetMode_TierB_Compressed
                              : HDArrayBudgetMode_TierA_Compressed)
                       : HDArrayBudgetMode_TierA_RGBA8Fallback;
    const HDArrayBudgetPlan plan = HDArray_BuildBudgetPlan(effectiveMode, s_hdArray.maxArrayLayers);
    const HDArrayTierSpec &spec = plan.tiers[tier];
    if (spec.layers == 0u || spec.bucketSize == 0u)
    {
        bucket.failed = true;
        return false;
    }

    // Always enforce the active mode's hard VRAM cap (e.g. never raise Tier B's 750 MB cap to 1.5 GB)
    const uint64_t activeHardCap = HDArray_ActiveHardVramCapBytes(s_hdArray.mode);
    const uint64_t tierBytesAll3 = spec.mippedBytesPerArray * uint64_t(HDArrayChannel_Count);
    if (s_hdArray.trackedArrayVramBytes + s_hdArray.trackedStandaloneVramBytes + tierBytesAll3 >
        activeHardCap)
    {
        Warning(
            Renderer,
            "HD array tier %u (%ux%u x %u) would exceed hard VRAM cap (%llu > %llu bytes); falling back to 2D",
            (unsigned int)tier,
            (unsigned int)spec.bucketSize,
            (unsigned int)spec.bucketSize,
            (unsigned int)spec.layers,
            (unsigned long long)(s_hdArray.trackedArrayVramBytes +
                                 s_hdArray.trackedStandaloneVramBytes + tierBytesAll3),
            (unsigned long long)activeHardCap);
        bucket.failed = true;
        return false;
    }

    // Flush any stale GL error before checking allocation success
    while (glGetError() != GL_NO_ERROR)
    {
    }

    GLint savedActive = GL_TEXTURE0;
    GL_CHECK(glGetIntegerv(GL_ACTIVE_TEXTURE, &savedActive));

    const bool useTexStorage3D = HDArray_HasTexStorage3D();
    bool allocOk = true;
    texture_handle_t created[HDArrayChannel_Count] = {
        RENDER_TEXTUREHANDLE_INVALID,
        RENDER_TEXTUREHANDLE_INVALID,
        RENDER_TEXTUREHANDLE_INVALID,
    };

    for (int ch = 0; ch < HDArrayChannel_Count && allocOk; ++ch)
    {
        const GLenum fmt = GLenum(resolvedFormats[ch]);

        GLuint tex = 0;
        GL_CHECK(glGenTextures(1, &tex));
        if (tex == 0)
        {
            allocOk = false;
            break;
        }
        created[ch] = tex;
        GL_CHECK(glActiveTexture(GL_TEXTURE1 + ch));
        GL_CHECK(glBindTexture(GL_TEXTURE_2D_ARRAY, tex));

        if (useTexStorage3D)
        {
            glTexStorage3D(
                GL_TEXTURE_2D_ARRAY,
                GLsizei(spec.mipLevels),
                fmt,
                GLsizei(spec.bucketSize),
                GLsizei(spec.bucketSize),
                GLsizei(spec.layers));
        }
        else
        {
            uint32_t mipDim = spec.bucketSize;
            for (uint32_t level = 0; level < spec.mipLevels; ++level)
            {
                if (wantCompressed)
                {
                    const GLsizei imgBytes =
                        GLsizei(HDArray_CalcBC3LevelBytes(mipDim, mipDim) * uint64_t(spec.layers));
                    glCompressedTexImage3D(
                        GL_TEXTURE_2D_ARRAY,
                        GLint(level),
                        fmt,
                        GLsizei(mipDim),
                        GLsizei(mipDim),
                        GLsizei(spec.layers),
                        0,
                        imgBytes,
                        nullptr);
                }
                else
                {
                    glTexImage3D(
                        GL_TEXTURE_2D_ARRAY,
                        GLint(level),
                        GL_RGBA8,
                        GLsizei(mipDim),
                        GLsizei(mipDim),
                        GLsizei(spec.layers),
                        0,
                        GL_RGBA,
                        GL_UNSIGNED_BYTE,
                        nullptr);
                }
                if (mipDim > 1u)
                {
                    mipDim >>= 1u;
                }
            }
        }

        if (glGetError() != GL_NO_ERROR)
        {
            allocOk = false;
            break;
        }

        GL_CHECK(glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_BASE_LEVEL, 0));
        GL_CHECK(glTexParameteri(
            GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, GLint(spec.mipLevels - 1u)));
        GL_CHECK(glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
        GL_CHECK(glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
        GL_CHECK(glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
        GL_CHECK(glTexParameteri(
            GL_TEXTURE_2D_ARRAY,
            GL_TEXTURE_MIN_FILTER,
            (spec.mipLevels > 1u) ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR));
    }

    GL_CHECK(glActiveTexture(GLenum(savedActive)));
    RenderState_InvalidateArrayUnits();

    if (!allocOk)
    {
        for (int ch = 0; ch < HDArrayChannel_Count; ++ch)
        {
            if (created[ch] != RENDER_TEXTUREHANDLE_INVALID && created[ch] != 0)
            {
                GL_CHECK(glDeleteTextures(1, &created[ch]));
            }
        }
        bucket.failed = true;
        Warning(
            Renderer,
            "HD array tier %u (%ux%u x %u, compressed=%d) allocation failed; falling back to 2D",
            (unsigned int)tier,
            (unsigned int)spec.bucketSize,
            (unsigned int)spec.bucketSize,
            (unsigned int)spec.layers,
            wantCompressed ? 1 : 0);
        return false;
    }

    bucket.allocated = true;
    bucket.compressed = wantCompressed;
    bucket.bucketSize = spec.bucketSize;
    bucket.mipLevels = spec.mipLevels;
    bucket.layers = spec.layers;
    bucket.allocatedVramBytes = tierBytesAll3;
    for (int ch = 0; ch < HDArrayChannel_Count; ++ch)
    {
        bucket.arrays[ch] = created[ch];
        bucket.internalFormats[ch] = resolvedFormats[ch];
    }
    bucket.lru.Init(tier, spec.layers);
    s_hdArray.trackedArrayVramBytes += tierBytesAll3;

    if (artarray_log_enabled())
    {
        fprintf(
            stderr,
            "[artarray] alloc hd-tier=%d size=%ux%u layers=%u mips=%u compressed=%d "
            "storage=%s arrays=(%u,%u,%u) vram=%.2fMB totalVram=%.2fMB\n",
            int(tier),
            (unsigned int)bucket.bucketSize,
            (unsigned int)bucket.bucketSize,
            (unsigned int)bucket.layers,
            (unsigned int)bucket.mipLevels,
            bucket.compressed ? 1 : 0,
            useTexStorage3D ? "glTexStorage3D" : "glTexImage3D",
            (unsigned int)bucket.arrays[HDArrayChannel_Albedo],
            (unsigned int)bucket.arrays[HDArrayChannel_Normal],
            (unsigned int)bucket.arrays[HDArrayChannel_Emissive],
            double(tierBytesAll3) / 1000000.0,
            double(s_hdArray.trackedArrayVramBytes + s_hdArray.trackedStandaloneVramBytes) /
                1000000.0);
    }

    return true;
}

void Render_HDArrayShutdown()
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        RenderGPUDevice_HDArrayShutdown();
        return;
    }
#endif
    if (g_renderCmdList != nullptr && g_renderCmdList->immediateMode)
    {
        RenderBatch_Flush(&g_renderCmdList->state);
    }

    uint32_t allocatedMask = 0;
    uint64_t totalEvictions = 0;
    uint64_t totalPinSkips = 0;
    uint32_t totalActive = 0;
    for (int i = 0; i < HDArrayTier_Count; ++i)
    {
        HDTierGpuBucket &b = s_hdArray.buckets[i];
        if (b.allocated)
        {
            allocatedMask |= (1u << i);
            totalEvictions += b.lru.Evictions();
            totalPinSkips += b.lru.SameFramePinSkips();
            totalActive += b.lru.ActiveCount();
        }
    }

    if (artarray_log_enabled())
    {
        fprintf(
            stderr,
            "[artarray] hd-shutdown mode=%s allocatedMask=0x%x activeSlots=%u evictions=%llu "
            "pinSkips=%llu standaloneFallbacks=%llu arrayVram=%lluB standaloneVram=%lluB cap=%lluB\n",
            HDArray_ModeName(s_hdArray.mode),
            (unsigned int)allocatedMask,
            (unsigned int)totalActive,
            (unsigned long long)totalEvictions,
            (unsigned long long)totalPinSkips,
            (unsigned long long)s_hdArray.standaloneFallbacks,
            (unsigned long long)s_hdArray.trackedArrayVramBytes,
            (unsigned long long)s_hdArray.trackedStandaloneVramBytes,
            (unsigned long long)HDArray_ActiveHardVramCapBytes(s_hdArray.mode));
    }

    for (int i = 0; i < HDArrayTier_Count; ++i)
    {
        HDTierGpuBucket &b = s_hdArray.buckets[i];
        b.lru.InvalidateAll(HDArray_OnOwnerEvict);
        b.lru.Reset();
        if (!g_render.shutdown && g_render.context != nullptr)
        {
            for (int ch = 0; ch < HDArrayChannel_Count; ++ch)
            {
                if (b.arrays[ch] != RENDER_TEXTUREHANDLE_INVALID && b.arrays[ch] != 0)
                {
                    GL_CHECK(glDeleteTextures(1, &b.arrays[ch]));
                }
            }
        }
        b.allocated = false;
        b.failed = false;
        b.bucketSize = 0;
        b.mipLevels = 1;
        b.layers = 0;
        b.allocatedVramBytes = 0;
        for (int ch = 0; ch < HDArrayChannel_Count; ++ch)
        {
            b.arrays[ch] = RENDER_TEXTUREHANDLE_INVALID;
            b.internalFormats[ch] = 0;
        }
    }
    s_hdArray.trackedArrayVramBytes = 0;
    if (!g_render.shutdown && g_render.context != nullptr)
    {
        RenderState_InvalidateArrayUnits();
    }
}

void Render_HDArraySetBudgetMode(HDArrayBudgetMode mode)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        RenderGPUDevice_HDArraySetBudgetMode(mode);
        return;
    }
#endif
    s_hdArray.modeEnvChecked = true;
    if (s_hdArray.mode == mode)
    {
        return;
    }
    // ADR-003 §3.6 #3: Explicitly destroy existing HD tier arrays BEFORE allowing
    // allocation in the new mode so Tier A -> Tier B transitions never spike VRAM.
    Render_HDArrayShutdown();
    s_hdArray.mode = mode;
    if (artarray_log_enabled())
    {
        fprintf(stderr, "[artarray] hd-mode switched -> %s\n", HDArray_ModeName(mode));
    }
}

HDArrayBudgetMode Render_HDArrayGetBudgetMode()
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return RenderGPUDevice_HDArrayGetBudgetMode();
    }
#endif
    HDArray_ApplyEnvModeIfUnset();
    return s_hdArray.mode;
}

void Render_HDArrayGetTelemetry(HDArrayTelemetry *outTelemetry)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        RenderGPUDevice_HDArrayGetTelemetry(outTelemetry);
        return;
    }
#endif
    if (outTelemetry == nullptr)
    {
        return;
    }
    HDArray_ApplyEnvModeIfUnset();
    HDArrayTelemetry t = {};
    t.mode = s_hdArray.mode;
    t.maxArrayLayers = s_hdArray.maxArrayLayers;
    t.standaloneFallbacks = s_hdArray.standaloneFallbacks;
    t.trackedArrayVramBytes = s_hdArray.trackedArrayVramBytes;
    t.trackedStandaloneVramBytes = s_hdArray.trackedStandaloneVramBytes;
    t.hardVramCapBytes = (s_hdArray.mode == HDArrayBudgetMode_TierB_Compressed)
                             ? HD_ARRAY_TIER_B_VRAM_CAP_BYTES
                             : HD_ARRAY_TIER_A_VRAM_CAP_BYTES;
    for (int i = 0; i < HDArrayTier_Count; ++i)
    {
        const HDTierGpuBucket &b = s_hdArray.buckets[i];
        if (b.allocated)
        {
            t.allocatedTiersMask |= (1u << i);
            t.tierCapacity[i] = b.layers;
            t.tierActive[i] = b.lru.ActiveCount();
            t.evictions += b.lru.Evictions();
            t.sameFramePinSkips += b.lru.SameFramePinSkips();
        }
    }
    *outTelemetry = t;
}

bool Render_IsArtArrayTexture(texture_handle_t tex)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return RenderGPUDevice_IsArtArrayTexture(tex);
    }
#endif
    if (tex == RENDER_TEXTUREHANDLE_INVALID || tex == 0)
    {
        return false;
    }
    if (tex == s_artArrayTexture)
    {
        return true;
    }
    for (int i = 0; i < HDArrayTier_Count; ++i)
    {
        if (s_hdArray.buckets[i].allocated &&
            s_hdArray.buckets[i].arrays[HDArrayChannel_Albedo] == tex)
        {
            return true;
        }
    }
    return false;
}

void Render_GetPairedMaterialArrays(
    texture_handle_t albedoArray,
    texture_handle_t &outNormalArray,
    texture_handle_t &outEmissiveArray)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        RenderGPUDevice_GetPairedMaterialArrays(albedoArray, outNormalArray, outEmissiveArray);
        return;
    }
#endif
    outNormalArray = RENDER_TEXTUREHANDLE_INVALID;
    outEmissiveArray = RENDER_TEXTUREHANDLE_INVALID;
    if (albedoArray == RENDER_TEXTUREHANDLE_INVALID || albedoArray == 0)
    {
        return;
    }
    for (int i = 0; i < HDArrayTier_Count; ++i)
    {
        const HDTierGpuBucket &b = s_hdArray.buckets[i];
        if (b.allocated && b.arrays[HDArrayChannel_Albedo] == albedoArray)
        {
            outNormalArray = b.arrays[HDArrayChannel_Normal];
            outEmissiveArray = b.arrays[HDArrayChannel_Emissive];
            return;
        }
    }
}

void Render_HDTrackStandaloneVram(int64_t deltaBytes)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        RenderGPUDevice_HDTrackStandaloneVram(deltaBytes);
        return;
    }
#endif
    if (deltaBytes >= 0)
    {
        s_hdArray.trackedStandaloneVramBytes += uint64_t(deltaBytes);
    }
    else
    {
        const uint64_t sub = uint64_t(-deltaBytes);
        s_hdArray.trackedStandaloneVramBytes =
            (s_hdArray.trackedStandaloneVramBytes > sub)
                ? (s_hdArray.trackedStandaloneVramBytes - sub)
                : 0ULL;
    }
}

bool Render_HDArrayCanAllocateVram(uint64_t neededBytes)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return RenderGPUDevice_HDArrayCanAllocateVram(neededBytes);
    }
#endif
    HDArray_ApplyEnvModeIfUnset();
    const uint64_t cap = HDArray_ActiveHardVramCapBytes(s_hdArray.mode);
    const uint64_t used = s_hdArray.trackedArrayVramBytes + s_hdArray.trackedStandaloneVramBytes;
    return used <= cap && neededBytes <= (cap - used);
}

void Render_HDArrayTouch(int8_t tier, int layer, CRenderTexture *owner, uint32_t generation)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        RenderGPUDevice_HDArrayTouch(tier, layer, owner, generation);
        return;
    }
#endif
    if (tier < 0 || tier >= HDArrayTier_Count || !s_hdArray.buckets[tier].allocated)
    {
        return;
    }
    s_hdArray.buckets[tier].lru.Touch(layer, owner, generation, s_hdArray.currentFrameId);
}

void Render_HDArrayRelease(int8_t tier, int layer, CRenderTexture *owner, uint32_t generation)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        RenderGPUDevice_HDArrayRelease(tier, layer, owner, generation);
        return;
    }
#endif
    if (tier < 0 || tier >= HDArrayTier_Count || !s_hdArray.buckets[tier].allocated)
    {
        return;
    }
    s_hdArray.buckets[tier].lru.Release(layer, owner, generation);
}

static void HDArray_UploadNeutralCompressedMip(
    GLenum internalFormat,
    HDArrayChannel channel,
    uint32_t mipLevel,
    int layer,
    uint32_t uploadW,
    uint32_t uploadH)
{
    const uint64_t byteCount = HDArray_CalcBC3LevelBytes(uploadW, uploadH);
    const size_t numBlocks = size_t(byteCount / 16ULL);
    uint8_t block[16];
    HDArray_MakeNeutralBC3Block(channel, block);
    std::vector<uint8_t> buf(size_t(byteCount), 0u);
    for (size_t b = 0; b < numBlocks; ++b)
    {
        memcpy(buf.data() + b * 16u, block, 16u);
    }
    GL_CHECK(glCompressedTexSubImage3D(
        GL_TEXTURE_2D_ARRAY,
        GLint(mipLevel),
        0,
        0,
        GLint(layer),
        GLsizei(uploadW),
        GLsizei(uploadH),
        1,
        internalFormat,
        GLsizei(byteCount),
        buf.data()));
}

HDArrayPlacement Render_HDArrayUpload(CRenderTexture *owner, const HDArrayUploadDesc &desc)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return RenderGPUDevice_HDArrayUpload(owner, desc);
    }
#endif
    HDArrayPlacement place = {};
    place.usedStandaloneFallback = true;

    if (owner == nullptr || g_render.shutdown || art_array_off_by_env() ||
        desc.physicalWidth == 0 || desc.physicalHeight == 0 || desc.mipCount == 0 ||
        desc.albedoMips == nullptr || desc.albedoMips[0].data == nullptr)
    {
        s_hdArray.standaloneFallbacks++;
        return place;
    }

    const int8_t tier = HDArray_SelectTierForSize(desc.physicalWidth, desc.physicalHeight);
    if (tier == HDArrayTier_Invalid)
    {
        // > 512px sprites fall back cleanly to standalone 2D upload
        s_hdArray.standaloneFallbacks++;
        return place;
    }

    const uint32_t desiredFormats[HDArrayChannel_Count] = {
        desc.internalFormatAlbedo,
        desc.internalFormatNormal,
        desc.internalFormatEmissive,
    };
    if (!HDArray_AllocateTier(tier, desc.compressed, desiredFormats))
    {
        s_hdArray.standaloneFallbacks++;
        return place;
    }

    HDTierGpuBucket &bucket = s_hdArray.buckets[tier];
    const HDMipLevelUpload *channelMips[HDArrayChannel_Count] = {
        desc.albedoMips,
        desc.normalMips,
        desc.emissiveMips,
    };

    // Pre-validate compressed mip buffer sizes BEFORE touching the LRU allocator or GL state.
    if (bucket.compressed)
    {
        const uint32_t providedLevels =
            (desc.mipCount < bucket.mipLevels) ? desc.mipCount : bucket.mipLevels;
        for (int ch = 0; ch < HDArrayChannel_Count; ++ch)
        {
            const HDMipLevelUpload *mips = channelMips[ch];
            if (mips == nullptr || mips[0].data == nullptr)
            {
                continue;
            }
            uint32_t bucketMipDim = bucket.bucketSize;
            for (uint32_t m = 0; m < providedLevels; ++m)
            {
                const HDMipLevelUpload &mip = mips[m];
                uint32_t uploadW = 0;
                uint32_t uploadH = 0;
                HDArray_CalcCompressedMipUploadRect(
                    (mip.paddedWidth > 0u) ? mip.paddedWidth : mip.width,
                    (mip.paddedHeight > 0u) ? mip.paddedHeight : mip.height,
                    bucketMipDim,
                    uploadW,
                    uploadH);
                const uint64_t expectedBytes = HDArray_CalcBC3LevelBytes(uploadW, uploadH);
                if (mip.data == nullptr || uint64_t(mip.dataSize) != expectedBytes)
                {
                    s_hdArray.standaloneFallbacks++;
                    return place;
                }
                if (bucketMipDim > 1u)
                {
                    bucketMipDim >>= 1u;
                }
            }
        }
    }

    // Flush any pending batch BEFORE mutating a live tier bucket or modifying unit 1..3 bindings
    if (g_renderCmdList != nullptr && g_renderCmdList->immediateMode)
    {
        RenderBatch_Flush(&g_renderCmdList->state);
    }

    int layer = -1;
    uint32_t generation = 0;
    bool evicted = false;
    if (!bucket.lru.AllocateOrEvict(
            owner, s_hdArray.currentFrameId, HDArray_OnOwnerEvict, layer, generation, evicted))
    {
        // Single-frame overflow: all slots in this tier are pinned to currentFrameId.
        // Fall back gracefully to standalone 2D upload without corrupting pending batches.
        s_hdArray.standaloneFallbacks++;
        if (artarray_log_enabled())
        {
            fprintf(
                stderr,
                "[artarray] hd-tier=%d all %u slots pinned in frame=%llu -> standalone 2D fallback\n",
                int(tier),
                (unsigned int)bucket.layers,
                (unsigned long long)s_hdArray.currentFrameId);
        }
        return place;
    }

    const HDArrayBlockPadding pad =
        HDArray_ComputeBlockPadding(desc.physicalWidth, desc.physicalHeight, bucket.bucketSize);

    GLint savedActive = GL_TEXTURE0;
    GL_CHECK(glGetIntegerv(GL_ACTIVE_TEXTURE, &savedActive));
    GL_CHECK(glPixelStorei(GL_UNPACK_ALIGNMENT, 1));

    for (int ch = 0; ch < HDArrayChannel_Count; ++ch)
    {
        const HDArrayChannel channel = HDArrayChannel(ch);
        const HDMipLevelUpload *mips = channelMips[ch];
        const bool hasChannelData = (mips != nullptr && mips[0].data != nullptr);

        GL_CHECK(glActiveTexture(GL_TEXTURE1 + ch));
        GL_CHECK(glBindTexture(GL_TEXTURE_2D_ARRAY, bucket.arrays[ch]));

        if (bucket.compressed)
        {
            // Upload pre-baked KTX2 mip levels via glCompressedTexSubImage3D (NEVER glGenerateMipmap!).
            // For omitted _n/_e channels or trailing mips when desc.mipCount < bucket.mipLevels,
            // deterministically upload valid neutral BC3/DXT5nm blocks so neither stale VRAM
            // from evicted sprites nor uninitialized mips can ever be sampled.
            const uint32_t providedLevels =
                hasChannelData
                    ? ((desc.mipCount < bucket.mipLevels) ? desc.mipCount : bucket.mipLevels)
                    : 0u;
            uint32_t bucketMipDim = bucket.bucketSize;
            uint32_t mipW = desc.physicalWidth;
            uint32_t mipH = desc.physicalHeight;
            for (uint32_t m = 0; m < bucket.mipLevels; ++m)
            {
                if (m < providedLevels)
                {
                    const HDMipLevelUpload &mip = mips[m];
                    uint32_t uploadW = 0;
                    uint32_t uploadH = 0;
                    HDArray_CalcCompressedMipUploadRect(
                        (mip.paddedWidth > 0u) ? mip.paddedWidth : mip.width,
                        (mip.paddedHeight > 0u) ? mip.paddedHeight : mip.height,
                        bucketMipDim,
                        uploadW,
                        uploadH);
                    GL_CHECK(glCompressedTexSubImage3D(
                        GL_TEXTURE_2D_ARRAY,
                        GLint(m),
                        0,
                        0,
                        GLint(layer),
                        GLsizei(uploadW),
                        GLsizei(uploadH),
                        1,
                        GLenum(bucket.internalFormats[ch]),
                        GLsizei(mip.dataSize),
                        mip.data));
                }
                else
                {
                    uint32_t uploadW = 0;
                    uint32_t uploadH = 0;
                    HDArray_CalcCompressedMipUploadRect(
                        mipW, mipH, bucketMipDim, uploadW, uploadH);
                    HDArray_UploadNeutralCompressedMip(
                        GLenum(bucket.internalFormats[ch]),
                        channel,
                        m,
                        layer,
                        uploadW,
                        uploadH);
                }

                if (bucketMipDim > 1u)
                {
                    bucketMipDim >>= 1u;
                }
                if (mipW > 1u)
                {
                    mipW >>= 1u;
                }
                if (mipH > 1u)
                {
                    mipH >>= 1u;
                }
            }
        }
        else
        {
            // Uncompressed RGBA8 upload into GL_LINEAR bucket:
            // ALWAYS include at least a +1 edge-clamped gutter when src < bucketSize
            // (even for 4px-aligned sprites like 88x88) and explicitly fill omitted
            // _n/_e channels with ADR-003 §3.1 neutral defaults (flat normal / zero emissive).
            const uint32_t srcW = desc.physicalWidth;
            const uint32_t srcH = desc.physicalHeight;
            uint32_t dstW = 0;
            uint32_t dstH = 0;
            HDArray_CalcUncompressedGutterRect(srcW, srcH, bucket.bucketSize, dstW, dstH);

            if (!hasChannelData)
            {
                const uint32_t fillPixel = HDArray_NeutralRgba8Pixel(channel);
                std::vector<uint32_t> neutral(size_t(dstW) * size_t(dstH), fillPixel);
                GL_CHECK(glTexSubImage3D(
                    GL_TEXTURE_2D_ARRAY,
                    0,
                    0,
                    0,
                    GLint(layer),
                    GLsizei(dstW),
                    GLsizei(dstH),
                    1,
                    GL_RGBA,
                    GL_UNSIGNED_BYTE,
                    neutral.data()));
            }
            else if (dstW == srcW && dstH == srcH)
            {
                GL_CHECK(glTexSubImage3D(
                    GL_TEXTURE_2D_ARRAY,
                    0,
                    0,
                    0,
                    GLint(layer),
                    GLsizei(srcW),
                    GLsizei(srcH),
                    1,
                    GL_RGBA,
                    GL_UNSIGNED_BYTE,
                    mips[0].data));
            }
            else
            {
                std::vector<uint32_t> padded(size_t(dstW) * size_t(dstH), 0u);
                const auto *src = static_cast<const uint32_t *>(mips[0].data);
                for (uint32_t y = 0; y < dstH; ++y)
                {
                    const uint32_t sy = (y < srcH) ? y : (srcH - 1u);
                    const uint32_t *srcRow = src + size_t(sy) * size_t(srcW);
                    uint32_t *dstRow = padded.data() + size_t(y) * size_t(dstW);
                    for (uint32_t x = 0; x < dstW; ++x)
                    {
                        const uint32_t sx = (x < srcW) ? x : (srcW - 1u);
                        dstRow[x] = srcRow[sx];
                    }
                }
                GL_CHECK(glTexSubImage3D(
                    GL_TEXTURE_2D_ARRAY,
                    0,
                    0,
                    0,
                    GLint(layer),
                    GLsizei(dstW),
                    GLsizei(dstH),
                    1,
                    GL_RGBA,
                    GL_UNSIGNED_BYTE,
                    padded.data()));
            }
        }
    }

    GL_CHECK(glActiveTexture(GLenum(savedActive)));
    RenderState_InvalidateArrayUnits();

    place.tier = tier;
    place.layer = layer;
    place.generation = generation;
    place.albedoArray = bucket.arrays[HDArrayChannel_Albedo];
    place.normalArray = bucket.arrays[HDArrayChannel_Normal];
    place.emissiveArray = bucket.arrays[HDArrayChannel_Emissive];
    place.artU = pad.artU;
    place.artV = pad.artV;
    place.usedStandaloneFallback = false;
    return place;
}

texture_handle_t Render_CreateTexture2DRGBA8(uint32_t width, uint32_t height, const void *rgbaPixels)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return RenderGPUDevice_CreateTexture2DRGBA8(width, height, rgbaPixels);
    }
#endif
    if (g_render.shutdown || g_render.context == nullptr || width == 0u || height == 0u)
    {
        return RENDER_TEXTUREHANDLE_INVALID;
    }

    GLint savedTex = 0;
    GL_CHECK(glGetIntegerv(GL_TEXTURE_BINDING_2D, &savedTex));

    texture_handle_t tex = RENDER_TEXTUREHANDLE_INVALID;
    GL_CHECK(glPixelStorei(GL_UNPACK_ALIGNMENT, 1));
    GL_CHECK(glGenTextures(1, &tex));
    if (tex == 0)
    {
        return RENDER_TEXTUREHANDLE_INVALID;
    }
    GLTextureTracker_OnBind("CreateTexture2DRGBA8", tex);
    GL_CHECK(glBindTexture(GL_TEXTURE_2D, tex));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
    GL_CHECK(glTexImage2D(
        GL_TEXTURE_2D,
        0,
        GL_RGBA8,
        GLsizei(width),
        GLsizei(height),
        0,
        GL_RGBA,
        GL_UNSIGNED_BYTE,
        rgbaPixels));

    GL_CHECK(glBindTexture(GL_TEXTURE_2D, GLuint(savedTex)));
    return tex;
}

texture_handle_t Render_CreateTexture2DCompressed(
    uint32_t width,
    uint32_t height,
    uint32_t internalFormat,
    const HDMipLevelUpload *mips,
    uint32_t mipCount)
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return RenderGPUDevice_CreateTexture2DCompressed(
            width, height, internalFormat, mips, mipCount);
    }
#endif
    if (g_render.shutdown || g_render.context == nullptr || width == 0u || height == 0u ||
        mips == nullptr || mipCount == 0u)
    {
        return RENDER_TEXTUREHANDLE_INVALID;
    }

    GLint savedTex = 0;
    GL_CHECK(glGetIntegerv(GL_TEXTURE_BINDING_2D, &savedTex));

    texture_handle_t tex = RENDER_TEXTUREHANDLE_INVALID;
    GL_CHECK(glGenTextures(1, &tex));
    if (tex == 0)
    {
        return RENDER_TEXTUREHANDLE_INVALID;
    }
    GLTextureTracker_OnBind("CreateTexture2DCompressed", tex);
    GL_CHECK(glBindTexture(GL_TEXTURE_2D, tex));

    const GLenum fmt =
        (internalFormat != 0u) ? GLenum(internalFormat) : GLenum(GL_COMPRESSED_RGBA_S3TC_DXT5_EXT);
    uint32_t uploaded = 0;
    for (uint32_t m = 0; m < mipCount; ++m)
    {
        const HDMipLevelUpload &mip = mips[m];
        if (mip.data == nullptr || mip.dataSize == 0u)
        {
            break;
        }
        const uint32_t mw = (mip.paddedWidth > 0u) ? mip.paddedWidth : HDArray_AlignBlock4(mip.width);
        const uint32_t mh = (mip.paddedHeight > 0u) ? mip.paddedHeight : HDArray_AlignBlock4(mip.height);
        GL_CHECK(glCompressedTexImage2D(
            GL_TEXTURE_2D,
            GLint(m),
            fmt,
            GLsizei(mw),
            GLsizei(mh),
            0,
            GLsizei(mip.dataSize),
            mip.data));
        ++uploaded;
    }

    if (uploaded == 0u)
    {
        GL_CHECK(glDeleteTextures(1, &tex));
        GL_CHECK(glBindTexture(GL_TEXTURE_2D, GLuint(savedTex)));
        return RENDER_TEXTUREHANDLE_INVALID;
    }

    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, GLint(uploaded - 1u)));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
    GL_CHECK(glTexParameteri(
        GL_TEXTURE_2D,
        GL_TEXTURE_MIN_FILTER,
        (uploaded > 1u) ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR));

    GL_CHECK(glBindTexture(GL_TEXTURE_2D, GLuint(savedTex)));
    return tex;
}


void Render_ResetCmdList(RenderCmdList *cmdList, RenderState state)
{
    assert(cmdList);

    cmdList->remainingSize = cmdList->size;
    cmdList->state = state;
}

struct FrameTimeRing
{
    double samples[RENDER_CPU_FRAME_RING_CAPACITY];
    uint32_t writeIdx = 0;
    uint32_t ringCount = 0;
    uint32_t totalSamples = 0;
    double sumMs = 0.0;
    double maxMs = 0.0;

    void Record(double ms)
    {
        samples[writeIdx] = ms;
        writeIdx = (writeIdx + 1) % RENDER_CPU_FRAME_RING_CAPACITY;
        if (ringCount < RENDER_CPU_FRAME_RING_CAPACITY)
        {
            ringCount++;
        }
        totalSamples++;
        sumMs += ms;
        if (ms > maxMs)
        {
            maxMs = ms;
        }
    }

    void Compute(
        double *scratch,
        uint32_t *outSamples,
        double *outAvgMs,
        double *outP95Ms,
        double *outMaxMs) const
    {
        if (outSamples != nullptr)
        {
            *outSamples = totalSamples;
        }
        if (totalSamples == 0 || ringCount == 0)
        {
            *outAvgMs = 0.0;
            *outP95Ms = 0.0;
            *outMaxMs = 0.0;
            return;
        }

        *outAvgMs = sumMs / double(totalSamples);
        *outMaxMs = maxMs;

        memcpy(scratch, samples, sizeof(double) * ringCount);
        size_t p95Idx = ((size_t(ringCount) * 95 + 99) / 100) - 1;
        if (p95Idx >= ringCount)
        {
            p95Idx = ringCount - 1;
        }
        std::nth_element(scratch, scratch + p95Idx, scratch + ringCount);
        *outP95Ms = scratch[p95Idx];
    }

    void Reset()
    {
        writeIdx = 0;
        ringCount = 0;
        totalSamples = 0;
        sumMs = 0.0;
        maxMs = 0.0;
    }
};

static FrameTimeRing s_wallFrameRing;
static FrameTimeRing s_cpuFrameRing;
static FrameTimeRing s_gpuFrameRing;
static double s_frameTimeScratch[RENDER_CPU_FRAME_RING_CAPACITY];

// ---------------------------------------------------------------------------
// Opt-in non-blocking ping-pong GL_TIME_ELAPSED GPU timer queries
// (XUO_GPU_TIMER=1). Zero overhead when unset; never stalls with synchronous
// waits (polls GL_QUERY_RESULT_AVAILABLE on prior frames in FIFO order).
// ---------------------------------------------------------------------------
static constexpr uint32_t GPU_TIMER_RING_SIZE = 4;
static bool s_gpuTimerInitialized = false;
static bool s_gpuTimerEnabled = false;
static bool s_gpuQueryActive = false;
static GLuint s_gpuQueries[GPU_TIMER_RING_SIZE] = { 0, 0, 0, 0 };
static bool s_gpuSlotPending[GPU_TIMER_RING_SIZE] = { false, false, false, false };
static uint32_t s_gpuWriteSlot = 0;
static uint32_t s_gpuReadSlot = 0;
static uint32_t s_gpuPendingCount = 0;
static uint32_t s_gpuDroppedFrames = 0;
static double s_gpuLastFrameMs = 0.0;
static uint64_t s_gpuWindowCounter = 0;

static bool GpuTimerProcsAvailable()
{
#if defined(USE_GLES) || defined(XUO_GLES_DESKTOP) || defined(XUO_GL_RUNTIME)
    return _xuo_glGenQueries != nullptr && _xuo_glDeleteQueries != nullptr &&
           _xuo_glBeginQuery != nullptr && _xuo_glEndQuery != nullptr &&
           _xuo_glGetQueryObjectui64v != nullptr;
#elif defined(USE_GL3W)
    return glGenQueries != nullptr && glDeleteQueries != nullptr && glBeginQuery != nullptr &&
           glEndQuery != nullptr && glGetQueryObjectui64v != nullptr;
#else
    return false;
#endif
}

static bool GpuTimerEnvEnabled()
{
    const char *v = getenv("XUO_GPU_TIMER");
    return v != nullptr && v[0] != '\0' && v[0] != '0';
}

static void Render_GpuTimerEnsureInit()
{
    if (s_gpuTimerInitialized)
    {
        return;
    }
    s_gpuTimerInitialized = true;
    if (!GpuTimerEnvEnabled())
    {
        s_gpuTimerEnabled = false;
        return;
    }
    if (!GpuTimerProcsAvailable())
    {
        Warning(
            Renderer,
            "XUO_GPU_TIMER=1 requested, but GL timer-query entry points are unavailable on this driver");
        s_gpuTimerEnabled = false;
        return;
    }
    GL_CHECK(glGenQueries(GPU_TIMER_RING_SIZE, s_gpuQueries));
    for (uint32_t i = 0; i < GPU_TIMER_RING_SIZE; ++i)
    {
        s_gpuSlotPending[i] = false;
    }
    s_gpuWriteSlot = 0;
    s_gpuReadSlot = 0;
    s_gpuPendingCount = 0;
    s_gpuDroppedFrames = 0;
    s_gpuLastFrameMs = 0.0;
    s_gpuQueryActive = false;
    s_gpuWindowCounter = SDL_GetPerformanceCounter();
    s_gpuTimerEnabled = true;
    Info(
        Renderer,
        "GPU timer queries enabled (XUO_GPU_TIMER=1, ping-pong ring=%u, non-blocking GL_TIME_ELAPSED)",
        GPU_TIMER_RING_SIZE);
}

static void Render_GpuTimerPollCompleted()
{
    if (!s_gpuTimerEnabled || s_gpuPendingCount == 0)
    {
        return;
    }
    while (s_gpuPendingCount > 0 && s_gpuSlotPending[s_gpuReadSlot])
    {
        GLuint64 available = 0;
        GL_CHECK(glGetQueryObjectui64v(
            s_gpuQueries[s_gpuReadSlot], GL_QUERY_RESULT_AVAILABLE, &available));
        if (available == 0)
        {
            break; // Never stall waiting for an in-flight GPU frame
        }
        GLuint64 elapsedNs = 0;
        GL_CHECK(glGetQueryObjectui64v(s_gpuQueries[s_gpuReadSlot], GL_QUERY_RESULT, &elapsedNs));
        const double gpuMs = double(elapsedNs) / 1000000.0;
        s_gpuLastFrameMs = gpuMs;
        s_gpuFrameRing.Record(gpuMs);
        s_gpuSlotPending[s_gpuReadSlot] = false;
        s_gpuReadSlot = (s_gpuReadSlot + 1) % GPU_TIMER_RING_SIZE;
        --s_gpuPendingCount;
    }
}

bool Render_GpuTimerEnabled()
{
    return s_gpuTimerEnabled;
}

void Render_GpuTimerBeginFrame()
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return;
    }
#endif
    Render_GpuTimerEnsureInit();
    if (!s_gpuTimerEnabled || s_gpuQueryActive || g_render.shutdown)
    {
        return;
    }
    if (s_gpuSlotPending[s_gpuWriteSlot])
    {
        // All ring slots are still in flight on the GPU; skip rather than stalling.
        ++s_gpuDroppedFrames;
        return;
    }
    GL_CHECK(glBeginQuery(GL_TIME_ELAPSED, s_gpuQueries[s_gpuWriteSlot]));
    s_gpuQueryActive = true;
}

void Render_GpuTimerEndFrame()
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return;
    }
#endif
    if (!s_gpuTimerEnabled || !s_gpuQueryActive || g_render.shutdown)
    {
        return;
    }
    GL_CHECK(glEndQuery(GL_TIME_ELAPSED));
    s_gpuQueryActive = false;
    s_gpuSlotPending[s_gpuWriteSlot] = true;
    s_gpuWriteSlot = (s_gpuWriteSlot + 1) % GPU_TIMER_RING_SIZE;
    ++s_gpuPendingCount;
}

static void Render_GpuTimerOnSwapPre()
{
    if (!s_gpuTimerEnabled)
    {
        return;
    }
    Render_GpuTimerEndFrame();
    Render_GpuTimerPollCompleted();

    static const uint64_t perfFreq = SDL_GetPerformanceFrequency();
    if (perfFreq == 0)
    {
        return;
    }
    const uint64_t now = SDL_GetPerformanceCounter();
    const double elapsedMs = double(now - s_gpuWindowCounter) * 1000.0 / double(perfFreq);
    if (elapsedMs >= 5000.0)
    {
        uint32_t samples = 0;
        double avgMs = 0.0;
        double p95Ms = 0.0;
        double maxMs = 0.0;
        s_gpuFrameRing.Compute(s_frameTimeScratch, &samples, &avgMs, &p95Ms, &maxMs);
        printf(
            "[gpu] %.1fms: samples=%u gpu avg=%.3fms p95=%.3fms max=%.3fms last=%.3fms "
            "(pending=%u dropped=%u)\n",
            elapsedMs,
            (unsigned int)samples,
            avgMs,
            p95Ms,
            maxMs,
            s_gpuLastFrameMs,
            (unsigned int)s_gpuPendingCount,
            (unsigned int)s_gpuDroppedFrames);
        fflush(stdout);
        s_gpuFrameRing.Reset();
        s_gpuDroppedFrames = 0;
        s_gpuWindowCounter = now;
    }
}

static void Render_GpuTimerOnSwapPost()
{
    if (!s_gpuTimerEnabled)
    {
        return;
    }
    Render_GpuTimerBeginFrame();
}

static void Render_GpuTimerShutdown()
{
    if (!s_gpuTimerEnabled)
    {
        return;
    }
    if (!g_render.shutdown && g_render.context != nullptr)
    {
        if (s_gpuQueryActive)
        {
            GL_CHECK(glEndQuery(GL_TIME_ELAPSED));
            s_gpuQueryActive = false;
            s_gpuSlotPending[s_gpuWriteSlot] = true;
            s_gpuWriteSlot = (s_gpuWriteSlot + 1) % GPU_TIMER_RING_SIZE;
            ++s_gpuPendingCount;
        }
        Render_GpuTimerPollCompleted();
        if (s_gpuFrameRing.totalSamples > 0)
        {
            uint32_t samples = 0;
            double avgMs = 0.0;
            double p95Ms = 0.0;
            double maxMs = 0.0;
            s_gpuFrameRing.Compute(s_frameTimeScratch, &samples, &avgMs, &p95Ms, &maxMs);
            printf(
                "[gpu] shutdown: samples=%u gpu avg=%.3fms p95=%.3fms max=%.3fms last=%.3fms "
                "(pending=%u dropped=%u)\n",
                (unsigned int)samples,
                avgMs,
                p95Ms,
                maxMs,
                s_gpuLastFrameMs,
                (unsigned int)s_gpuPendingCount,
                (unsigned int)s_gpuDroppedFrames);
            fflush(stdout);
        }
        GL_CHECK(glDeleteQueries(GPU_TIMER_RING_SIZE, s_gpuQueries));
    }
    for (uint32_t i = 0; i < GPU_TIMER_RING_SIZE; ++i)
    {
        s_gpuQueries[i] = 0;
        s_gpuSlotPending[i] = false;
    }
    s_gpuTimerInitialized = false;
    s_gpuTimerEnabled = false;
    s_gpuQueryActive = false;
    s_gpuPendingCount = 0;
}

void Render_PopulateGpuFrameStats(RenderFrameStats *stats)
{
    assert(stats);
    s_gpuFrameRing.Compute(
        s_frameTimeScratch,
        &stats->gpuSamples,
        &stats->gpuFrameAvgMs,
        &stats->gpuFrameP95Ms,
        &stats->gpuFrameMaxMs);
    stats->gpuLastFrameMs = s_gpuLastFrameMs;
}

void Render_ResetGpuFrameStats()
{
    s_gpuFrameRing.Reset();
    s_gpuLastFrameMs = 0.0;
    s_gpuDroppedFrames = 0;
}

// ---------------------------------------------------------------------------
// Startup shader-pipeline warm-up & foundation self-check (ADR-001a §3.5).
// Exercises required/optional GL proc resolution, #version 330 core / 300 es
// custom ShaderPipeline compilation + 64-byte Mat4 uniform (memcpy), guarded
// RenderState_SetupCachedState / SetViewParams, feedback-free nested
// CRenderFrameBuffer (RGBA16F + GL_DEPTH24_STENCIL8 -> RGBA8) with opt-in
// mipmaps, clean _pProg restoration, and RenderState_InvalidateCache() with
// zero residual state or frame-stats impact on Classic rendering.
// ---------------------------------------------------------------------------
bool Render_WarmUpShaderPipelines()
{
    if (g_render.shutdown || g_render.context == nullptr)
    {
        return false;
    }

#if defined(USE_GLES) || defined(XUO_GLES_DESKTOP) || defined(XUO_GL_RUNTIME)
    const bool requiredProcsOk =
        _xuo_glRenderbufferStorage != nullptr && _xuo_glFramebufferRenderbuffer != nullptr &&
        _xuo_glGenRenderbuffers != nullptr && _xuo_glDeleteRenderbuffers != nullptr &&
        _xuo_glBindRenderbuffer != nullptr && _xuo_glDepthMask != nullptr &&
        _xuo_glUniform4f != nullptr && _xuo_glUniform4fv != nullptr &&
        _xuo_glTexSubImage2D != nullptr && _xuo_glTexSubImage3D != nullptr &&
        _xuo_glDrawArraysInstanced != nullptr && _xuo_glDrawElementsInstanced != nullptr &&
        _xuo_glVertexAttribDivisor != nullptr && _xuo_glCompressedTexImage2D != nullptr &&
        _xuo_glCompressedTexSubImage2D != nullptr && _xuo_glCompressedTexImage3D != nullptr &&
        _xuo_glCompressedTexSubImage3D != nullptr && _xuo_glBlitFramebuffer != nullptr &&
        _xuo_glDrawBuffers != nullptr && _xuo_glGetUniformBlockIndex != nullptr &&
        _xuo_glUniformBlockBinding != nullptr && _xuo_glBindBufferBase != nullptr;
    const bool optTexStorage3D = (_xuo_glTexStorage3D != nullptr);
#elif defined(USE_GL3W)
    const bool requiredProcsOk =
        glRenderbufferStorage != nullptr && glFramebufferRenderbuffer != nullptr &&
        glGenRenderbuffers != nullptr && glDeleteRenderbuffers != nullptr &&
        glBindRenderbuffer != nullptr && glDepthMask != nullptr && glUniform4f != nullptr &&
        glUniform4fv != nullptr && glTexSubImage2D != nullptr && glTexSubImage3D != nullptr &&
        glDrawArraysInstanced != nullptr && glDrawElementsInstanced != nullptr &&
        glVertexAttribDivisor != nullptr && glCompressedTexImage2D != nullptr &&
        glCompressedTexSubImage2D != nullptr && glCompressedTexImage3D != nullptr &&
        glCompressedTexSubImage3D != nullptr && glBlitFramebuffer != nullptr &&
        glDrawBuffers != nullptr && glGetUniformBlockIndex != nullptr &&
        glUniformBlockBinding != nullptr && glBindBufferBase != nullptr;
    const bool optTexStorage3D = (glTexStorage3D != nullptr);
#else
    const bool requiredProcsOk = true;
    const bool optTexStorage3D = false;
#endif
    const bool optTimerQueries = GpuTimerProcsAvailable();

    const RenderFrameStats savedStats = g_frameStats;
    RenderCmdList *savedCmdList = g_renderCmdList;

    GLint savedViewport[4] = { 0, 0, 0, 0 };
    GLint savedFb = 0;
    GLint savedProg = 0;
    GLint savedTex = 0;
    GLint savedVao = 0;
    GLint savedVbo = 0;
    GL_CHECK(glGetIntegerv(GL_VIEWPORT, savedViewport));
    GL_CHECK(glGetIntegerv(GL_FRAMEBUFFER_BINDING, &savedFb));
    GL_CHECK(glGetIntegerv(GL_CURRENT_PROGRAM, &savedProg));
    GL_CHECK(glGetIntegerv(GL_TEXTURE_BINDING_2D, &savedTex));
    if (glctx_caps_get()->has_vao)
    {
        GL_CHECK(glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &savedVao));
    }
    GL_CHECK(glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &savedVbo));

    const glctx_shader_dialect *dialect = glctx_shader_dialect_get();
    char vsBuf[768];
    char fsBuf[768];
    snprintf(
        vsBuf,
        sizeof(vsBuf),
        "#version %s\n"
        "%s"
        "layout (location = 0) in vec3 inPos;\n"
        "uniform mat4 uCustomMvp;\n"
        "void main()\n"
        "{\n"
        "    gl_Position = uCustomMvp * vec4(inPos, 1.0);\n"
        "}\n",
        dialect->version,
        dialect->header_extra);
    snprintf(
        fsBuf,
        sizeof(fsBuf),
        "#version %s\n"
        "%s"
        "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
        "precision highp float;\n"
        "#else\n"
        "precision mediump float;\n"
        "#endif\n"
        "out highp vec4 xuo_fragColor;\n"
        "uniform int uMode;\n"
        "uniform float uGain;\n"
        "uniform vec2 uScale2;\n"
        "uniform vec3 uTint3;\n"
        "uniform vec4 uBias4;\n"
        "void main()\n"
        "{\n"
        "    vec3 c = uTint3 * uGain * (uScale2.x + uScale2.y + float(uMode));\n"
        "    xuo_fragColor = vec4(c, 1.0) + uBias4;\n"
        "}\n",
        dialect->version,
        dialect->header_extra);

    bool ok = requiredProcsOk;
    bool feedbackFreeOk = false;
    bool fboStackOk = false;
    bool mat4UniformOk = false;
    bool restoreProgOk = false;
    bool flushAfterInvalidateOk = false;
    bool freeWhileBoundOk = false;

    ShaderPipeline pip;
    if (ok && Render_CreateShaderPipeline(vsBuf, fsBuf, &pip))
    {
        const uint32_t uMvp = Render_GetUniformId(&pip, "uCustomMvp");
        const uint32_t uMode = Render_GetUniformId(&pip, "uMode");
        const uint32_t uGain = Render_GetUniformId(&pip, "uGain");
        const uint32_t uScale2 = Render_GetUniformId(&pip, "uScale2");
        const uint32_t uTint3 = Render_GetUniformId(&pip, "uTint3");
        const uint32_t uBias4 = Render_GetUniformId(&pip, "uBias4");
        ok = (uMvp != RENDER_SHADERUNIFORMID_INVALID && uMode != RENDER_SHADERUNIFORMID_INVALID &&
              uGain != RENDER_SHADERUNIFORMID_INVALID && uScale2 != RENDER_SHADERUNIFORMID_INVALID &&
              uTint3 != RENDER_SHADERUNIFORMID_INVALID && uBias4 != RENDER_SHADERUNIFORMID_INVALID);

        char scratchBuf[4096];
        RenderState initState = Render_DefaultState();
        initState.viewport = { 0, 16, 0, 0, -150, 150, 16, 1.f, false };
        RenderCmdList tmpList(scratchBuf, sizeof(scratchBuf), initState, true);
        g_renderCmdList = &tmpList;

        CRenderFrameBuffer outerFbo;
        CRenderFrameBuffer innerFbo;
        const bool outerInit =
            outerFbo.Init(16, 16, TextureGPUFormat::TextureGPUFormat_RGBA16F, true);
        const bool innerInit =
            innerFbo.Init(8, 8, TextureGPUFormat::TextureGPUFormat_RGBA8, false);
        if (ok && outerInit && innerInit)
        {
            // Verify feedback-free FBO binding: bind _whiteTex on GL_TEXTURE_2D,
            // then bind outerFbo and confirm GL_TEXTURE_BINDING_2D != outerFbo.texture.
            GL_CHECK(glBindTexture(GL_TEXTURE_2D, _whiteTex));
            if (outerFbo.Use())
            {
                GLint boundTexDuringFbo = 0;
                GL_CHECK(glGetIntegerv(GL_TEXTURE_BINDING_2D, &boundTexDuringFbo));
                feedbackFreeOk = ((GLuint)boundTexDuringFbo != outerFbo.GetTexture());

                if (innerFbo.Use())
                {
                    const bool depthAtInner = (CRenderFrameBuffer::GetStackDepth() == 2);
                    innerFbo.Release(false);
                    const bool restoredOuter =
                        (CRenderFrameBuffer::GetStackDepth() == 1 &&
                         tmpList.state.framebuffer.handle == outerFbo.GetFrameBuffer().handle);

                    // Bind custom ShaderPipeline and upload all 6 fixed uniform types
                    // including 64-byte Mat4 via memcpy(cmd.value.data, ...).
                    RenderState_SetShaderPipeline(&tmpList.state, &pip, true);

                    ShaderUniformCmd matCmd;
                    matCmd.id = uMvp;
                    matCmd.uniform_type = ShaderUniformType::ShaderUniformType_Mat4;
                    const glm::mat4 mvp(1.0f);
                    memcpy(matCmd.value.data, glm::value_ptr(mvp), 16 * sizeof(float));
                    mat4UniformOk = RenderState_SetShaderUniform(
                        &tmpList.state,
                        matCmd.id,
                        matCmd.value.data,
                        matCmd.uniform_type,
                        true);

                    const int32_t modeVal = 1;
                    const float gainVal = 1.0f;
                    const float scale2Val[2] = { 0.5f, 0.5f };
                    const float tint3Val[3] = { 1.0f, 1.0f, 1.0f };
                    const float bias4Val[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                    RenderState_SetShaderUniform(
                        &tmpList.state, uMode, &modeVal, ShaderUniformType::ShaderUniformType_Int1);
                    RenderState_SetShaderUniform(
                        &tmpList.state, uGain, &gainVal, ShaderUniformType::ShaderUniformType_Float1);
                    RenderState_SetShaderUniform(
                        &tmpList.state,
                        uScale2,
                        scale2Val,
                        ShaderUniformType::ShaderUniformType_Float2);
                    RenderState_SetShaderUniform(
                        &tmpList.state,
                        uTint3,
                        tint3Val,
                        ShaderUniformType::ShaderUniformType_Float3);
                    RenderState_SetShaderUniform(
                        &tmpList.state,
                        uBias4,
                        bias4Val,
                        ShaderUniformType::ShaderUniformType_Float4);

                    // Verify guarded SetViewParams & SetupCachedState with custom pipeline active.
                    RenderState_SetViewParams(
                        &tmpList.state, 0, 0, 16, 16, 16, 16, -150, 150, 1.0f, true, true);
                    RenderState_SetupCachedState(&tmpList.state, glm::mat4(1.0f));

                    // Warm-up 1-triangle draw into RGBA16F + depth/stencil FBO with glDepthMask.
                    const GenericVertex warmupTri[3] = {
                        { { -1.0f, -1.0f }, 0.0f, { 0.0f, 0.0f }, 0xffffffff, { 0.0f, 0.0f, 1.0f }, -1.0f },
                        { {  1.0f, -1.0f }, 0.0f, { 1.0f, 0.0f }, 0xffffffff, { 0.0f, 0.0f, 1.0f }, -1.0f },
                        { {  0.0f,  1.0f }, 0.0f, { 0.5f, 1.0f }, 0xffffffff, { 0.0f, 0.0f, 1.0f }, -1.0f },
                    };
                    const size_t warmupOffset =
                        Render_UploadVertices(warmupTri, sizeof(warmupTri));
                    Render_BindVertexRange(warmupOffset);
                    GL_CHECK(glDepthMask(GL_FALSE));
                    GL_CHECK(glDrawArrays(GL_TRIANGLES, 0, 3));
                    GL_CHECK(glDepthMask(GL_TRUE));
                    g_vboOffset = 0;

                    RenderState_DisableShaderPipeline(&tmpList.state, true);
                    GLint activeAfterDisable = 0;
                    GL_CHECK(glGetIntegerv(GL_CURRENT_PROGRAM, &activeAfterDisable));
                    restoreProgOk =
                        (activeAfterDisable == _pProg &&
                         tmpList.state.currentProgram == (uint32_t)_pProg);

                    outerFbo.Release(false);
                    fboStackOk =
                        (depthAtInner && restoredOuter &&
                         CRenderFrameBuffer::GetStackDepth() == 0 &&
                         tmpList.state.framebuffer.handle == RENDER_FRAMEBUFFER_INVALID);
                }
                else
                {
                    outerFbo.Release(false);
                }
            }
        }

        outerFbo.Free();
        innerFbo.Free();

        // Exercise Free()-while-bound (nested outer+inner FBOs freed while active)
        // and confirm clean stack unlink + stale-handle clearing.
        CRenderFrameBuffer boundOuter;
        CRenderFrameBuffer boundInner;
        if (boundOuter.Init(8, 8, TextureGPUFormat::TextureGPUFormat_RGBA8, false) &&
            boundInner.Init(4, 4, TextureGPUFormat::TextureGPUFormat_RGBA8, false) &&
            boundOuter.Use() && boundInner.Use())
        {
            // Free buried outer while inner is active, then free active inner.
            boundOuter.Free();
            const bool afterOuterFree = (CRenderFrameBuffer::GetStackDepth() == 1);
            boundInner.Free();
            freeWhileBoundOk =
                (afterOuterFree && CRenderFrameBuffer::GetStackDepth() == 0 &&
                 tmpList.state.framebuffer.handle == RENDER_FRAMEBUFFER_INVALID);
        }
        else
        {
            boundInner.Free();
            boundOuter.Free();
        }

        // Exercise RenderState_InvalidateCache() -> RenderState_FlushState()
        // (including with a custom ShaderPipeline active to verify no memcpy overlap
        // and no TextureType_Invalid GL_INVALID_ENUM).
        RenderState_SetShaderPipeline(&tmpList.state, &pip, true);
        RenderState_InvalidateCache();
        flushAfterInvalidateOk = RenderState_FlushState(&tmpList.state);
        RenderState_DisableShaderPipeline(&tmpList.state, true);

        Render_DestroyShaderPipeline(&pip);
        RenderState_InvalidateCache();
        g_renderCmdList = savedCmdList;
    }
    else
    {
        ok = false;
    }

    // Restore original GL bindings and stats so Classic rendering is untouched.
    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)savedFb));
    GL_CHECK(glViewport(savedViewport[0], savedViewport[1], savedViewport[2], savedViewport[3]));
    GL_CHECK(glUseProgram((GLuint)savedProg));
    GL_CHECK(glBindTexture(GL_TEXTURE_2D, (GLuint)savedTex));
    if (glctx_caps_get()->has_vao)
    {
        GL_CHECK(glBindVertexArray((GLuint)savedVao));
    }
    GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, (GLuint)savedVbo));
    g_frameStats = savedStats;
    RenderState_InvalidateCache();

    const GLenum finalErr = glGetError();
    const bool allOk =
        (ok && feedbackFreeOk && fboStackOk && mat4UniformOk && restoreProgOk &&
         flushAfterInvalidateOk && freeWhileBoundOk && finalErr == GL_NO_ERROR);
    Info(
        Renderer,
        "MOD-004 warm-up: dialect='#version %s' reqProcs=%d optTexStorage3D=%d optTimerQueries=%d "
        "mat4=%d fboStack=%d feedbackFree=%d restoreProg=%d flushAfterInv=%d freeWhileBound=%d "
        "glErr=0x%04x",
        dialect->version,
        requiredProcsOk ? 1 : 0,
        optTexStorage3D ? 1 : 0,
        optTimerQueries ? 1 : 0,
        mat4UniformOk ? 1 : 0,
        fboStackOk ? 1 : 0,
        feedbackFreeOk ? 1 : 0,
        restoreProgOk ? 1 : 0,
        flushAfterInvalidateOk ? 1 : 0,
        freeWhileBoundOk ? 1 : 0,
        (unsigned int)finalErr);
    return allOk;
}

void Render_RecordWallFrameMs(double frameMs)
{
    s_wallFrameRing.Record(frameMs);
}

void Render_RecordCpuFrameMs(double cpuMs)
{
    s_cpuFrameRing.Record(cpuMs);
}

double Render_ConsumeSwapWaitMs()
{
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        return RenderGPUDevice_ConsumeSwapWaitMs();
    }
#endif
    const double ms = s_lastSwapWaitMs;
    s_lastSwapWaitMs = 0.0;
    return ms;
}

void Render_PopulateCpuFrameStats(RenderFrameStats *stats)
{
    assert(stats);
    s_wallFrameRing.Compute(
        s_frameTimeScratch,
        &stats->frameSamples,
        &stats->frameAvgMs,
        &stats->frameP95Ms,
        &stats->frameMaxMs);
    s_cpuFrameRing.Compute(
        s_frameTimeScratch,
        nullptr,
        &stats->cpuFrameAvgMs,
        &stats->cpuFrameP95Ms,
        &stats->cpuFrameMaxMs);
    Render_PopulateGpuFrameStats(stats);
}

void Render_ResetCpuFrameStats()
{
    s_wallFrameRing.Reset();
    s_cpuFrameRing.Reset();
    s_lastSwapWaitMs = 0.0;
}

#endif // #if defined(USE_GL3) || defined(USE_GLES)
