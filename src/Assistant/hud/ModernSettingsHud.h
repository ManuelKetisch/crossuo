// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#if defined(XUO_ASSISTANT)

#include <stddef.h>
#include <stdint.h>

namespace xuoassist {
namespace hud {

// Live runtime telemetry supplied by the active renderer (e.g. HD2DGpuPipelines on SDL_GPU/Metal)
// without coupling the xuoassist static library to xuogpu or XUO_SDL_GPU compile macros.
struct ModernSettingsRuntimeInfo
{
    bool isGpuBackend = false;
    bool hd2dActive = false;
    int activeRendererTier = 0;
    const char *effectiveUpscalerName = "MMpx";
    const char *upscalerStatusReason = "Classic/Tier A crisp pixel-art upscaling";
    const char *activeUpscalerPassName = nullptr;
    bool fellBack = false;
    bool tierBActive = false;
    uint64_t tierBVramBytes = 0ull;
    uint64_t tierBUpscalerVramBytes = 0ull;
    uint32_t sceneWidth = 0u;
    uint32_t sceneHeight = 0u;
    uint32_t outputWidth = 0u;
    uint32_t outputHeight = 0u;
};

using ModernSettingsRuntimeQueryFn = void (*)(ModernSettingsRuntimeInfo *outInfo);

// Registers an optional live GPU/Tier B telemetry provider (called by HD2DGpuPipelines_Init).
void ModernSettingsHud_SetRuntimeQueryFn(ModernSettingsRuntimeQueryFn fn);

// Draws the unified Modern Settings drawer (extracted from ModernHudHost.cpp / MOD-015,
// extended for MOD-043 live RendererTier & UpscalerMode controls). Zero duplicate windows.
void ModernSettingsHud_Draw(bool *pOpen);

// Resets any transient UI state during ModernHud_Shutdown().
void ModernSettingsHud_Reset();

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
