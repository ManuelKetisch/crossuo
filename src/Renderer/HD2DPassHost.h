// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <stddef.h>
#include <stdint.h>

// ---------------------------------------------------------------------------
// Locked Cross-Slice ABI (BACKLOG.md §1.2, ADR-001a §3.3)
// Wave 1B (MOD-008), Wave 1C (MOD-010), and Wave 3B (MOD-024) bind strictly
// to these structs and function signatures — do NOT reorder or rename fields.
// ---------------------------------------------------------------------------

struct HD2DShadowCaster
{
    float worldX, worldY, worldZ;
    float halfWidth, height;
    uint32_t spriteId;
    uint8_t kind;
};

// Per-tile visible Pass 1a floor surface record.
// screenCornerY[4] stores the isometric diamond vertex screen-Y values in order:
//   [0] = Top (North), [1] = Left (West), [2] = Right (East), [3] = Bottom (South).
struct HD2DPass1aSurface
{
    int16_t tileX, tileY;
    int8_t surfaceZ;
    float maxPass1aPriorityZ;
    float screenCornerY[4];
};

enum HD2DShadowCasterKind : uint8_t
{
    HD2DShadowCasterKind_Static = 0,
    HD2DShadowCasterKind_Item = 1,
    HD2DShadowCasterKind_Mobile = 2,
    HD2DShadowCasterKind_TreeFoliage = 3,
};

void HD2DPassHost_RegisterPass1b(void (*fn)());
const HD2DShadowCaster *HD2DPassHost_GetShadowCasters(size_t *outCount);
const HD2DPass1aSurface *HD2DPassHost_FindPass1aSurface(int16_t x, int16_t y, int8_t refZ);
void HD2DPassHost_RegisterLightPass(void (*fn)());
void HD2DPassHost_BindSceneLightmap(uint32_t texId);

// ---------------------------------------------------------------------------
// Unregister helpers (for clean shutdown and unit tests)
// ---------------------------------------------------------------------------
void HD2DPassHost_UnregisterPass1b(void (*fn)());
void HD2DPassHost_UnregisterLightPass(void (*fn)());
size_t HD2DPassHost_GetPass1bCount();

// ---------------------------------------------------------------------------
// SDL_GPU-Shaped Explicit Frame & Pass Host Seam (ADR-001a §3.5)
// Keeps zero raw GL calls in GameScreen.cpp and isolates FBO / shader /
// depth-mask / composite resource lifetimes behind RenderCommands custom pass.
// ---------------------------------------------------------------------------
struct HD2DFrameDesc
{
    int viewportX = 0;           // Game window X in logical window coordinates
    int viewportY = 0;           // Game window Y in logical window coordinates
    int viewportWidth = 0;       // Game window logical width
    int viewportHeight = 0;      // Game window logical height
    int windowWidth = 0;         // Full window logical width
    int windowHeight = 0;        // Full window logical height
    float sceneScale = 1.0f;     // World zoom scale (g_GlobalScale)
    int cameraNearZ = -1024;
    int cameraFarZ = 1024;
    float worldDepthRef = 0.0f;  // float(playerX + playerY)
    int visualPreset = 0;        // 0=Classic, 1=HD2D_Diorama, 2=Gothic_Chiaroscuro
    bool ghostTint = false;      // Desaturated ghost composite when player is dead
    bool deathScreen = false;    // deathScreenTimer != 0
    bool usePhysicalRes = false; // Phase 1: false (logical-art res); Phase 4 HD packs: true
    float pixelScale = 1.0f;     // Backing pixel scale when usePhysicalRes == true
};

// Active preset queries (Classic == 0 bypasses Scene FBO & 3-pass split completely).
int HD2DPassHost_GetVisualPreset();
bool HD2DPassHost_IsActive();
int HD2DPassHost_GetUpscaleFilter();

// Per-frame Pre-Pass & Pass 1a recording helpers (O(1), zero heap churn per frame).
void HD2DPassHost_ClearFrameData();
void HD2DPassHost_AddShadowCaster(const HD2DShadowCaster &caster);
void HD2DPassHost_RecordPass1aSurface(
    int16_t tileX,
    int16_t tileY,
    int8_t surfaceZ,
    float priorityZ,
    const float screenCornerY[4]);

// Locked Pass 1b isometric depth bias formula (BACKLOG.md §1.2, ADR-001a §3.3).
float HD2DPassHost_ComputePass1bDepth(
    int16_t tileX, int16_t tileY, float worldDepthRef, float maxPass1aPriorityZ);

// Explicit render-pass boundaries (no raw GL calls in callers).
bool HD2DPassHost_BeginFrame(const HD2DFrameDesc &desc);
bool HD2DPassHost_BeginWorldPass(const HD2DFrameDesc &desc);
void HD2DPassHost_RestoreWorldViewParams(int nearZ, int farZ);
void HD2DPassHost_RunPass1b();
bool HD2DPassHost_RunLightPass();
void HD2DPassHost_EndWorldAndComposite(const HD2DFrameDesc &desc);

// First-activation shader/FBO warm-up (ADR-001a §3.5: avoids live Metal PSO stalls).
void HD2DPassHost_WarmUpIfNeeded();

// Read-only accessors for downstream passes (MOD-008..MOD-014, MOD-024).
uint32_t HD2DPassHost_GetSceneColorTexture();
uint32_t HD2DPassHost_GetSceneLightmapTexture();
int HD2DPassHost_GetSceneWidth();
int HD2DPassHost_GetSceneHeight();
const HD2DFrameDesc &HD2DPassHost_GetCurrentFrameDesc();

// Post-process seam for Wave 1C (MOD-011 DoF/Haze) & Wave 1F (MOD-014 Upscaling):
// Allows an intermediate pre-tonemap HDR input texture to replace the Scene FBO
// color texture for the current frame without rewriting Karis/tent bloom or ACES.
// Passing texId == 0 resets to the Scene FBO color texture.
void HD2DPassHost_BindPreTonemapInput(uint32_t texId, bool isLinearLit = false);
uint32_t HD2DPassHost_GetPreTonemapInputTexture();
bool HD2DPassHost_IsPreTonemapInputLinearLit();

// Explicit GPU & registry teardown (safe to call multiple times).
void HD2DPassHost_Shutdown();

// Shared CustomPassCmd userData payload for "HD2D_SetWorldViewParams" (used by GL3 & SDL_GPU).
struct HD2DWorldViewDispatchArgs
{
    HD2DFrameDesc desc;
    int nearZ = -1024;
    int farZ = 1024;
};

#if defined(XUO_SDL_GPU)
struct HD2DGpuSceneContext;
struct HD2DGpuCompositeDispatchArgs
{
    const HD2DGpuSceneContext *sceneCtx = nullptr;
    uint32_t sceneFbHandle = 0;
};
#endif
