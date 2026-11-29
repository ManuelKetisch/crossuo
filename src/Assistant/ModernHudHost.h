// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

// Opt-in Modern HUD overlay host (decoupled from X:UO Assist shell/enablement).

#if defined(XUO_ASSISTANT)

#include <common/fs.h>

struct TextFileWriter;

typedef void (*ModernHudDrawFn)();

// True when opt-in Modern HUD is enabled via modernconfig (independent of
// g_Config.AssistantEnabled and AssistantWindow_IsVisible()).
bool ModernHud_IsActive();

// True when Modern HUD is active, ImGui context is live, and ImGui wants mouse.
bool ModernHud_WantsMouse();

// Null-safe keyboard capture query for Modern HUD panels.
// Safe to call when ImGui context is null or Modern HUD is inactive.
bool ModernHud_WantsKeyboard();

// Extensible panel registration for Phase 2+ HUD widgets.
void ModernHud_RegisterPanel(const char *id, ModernHudDrawFn drawFn);
void ModernHud_UnregisterPanel(const char *id);

// Called once per ImGui frame from AssistantWindow_DrawOverlay when active.
void ModernHud_Draw();
void ModernHud_OpenCraftingMenu();

void ModernHud_LoadDesktopWindows(const fs_path &path);
void ModernHud_SaveDesktopWindows(TextFileWriter &writer);
void ModernHud_TrackDesktopWindows();

// Called during AssistantWindow_Shutdown to reset transient UI state.
void ModernHud_Shutdown();

#else

inline bool ModernHud_IsActive()
{
    return false;
}

inline bool ModernHud_WantsMouse()
{
    return false;
}

inline bool ModernHud_WantsKeyboard()
{
    return false;
}

#endif // XUO_ASSISTANT
