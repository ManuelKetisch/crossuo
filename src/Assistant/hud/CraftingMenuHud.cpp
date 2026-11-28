// SPDX-License-Identifier: AGPL-3.0-or-later

#include "CraftingMenuHud.h"

#include <cfloat>
#include <external/gfx/imgui/imgui.h>

#include "HudTheme.h"
#include "asset_GatherResource_js.h"
#include "../AssistantWindow.h"
#include "../script/scripthandle.h"

namespace xuoassist {
namespace hud {

namespace {

constexpr const char *ScriptPath = "builtin/GatherResource.js";

void StartGathering(const char *entryPoint)
{
    astr_t script(reinterpret_cast<const char *>(GatherResource_js), GatherResource_js_size);
    script += entryPoint;
    ScriptManager_Get()->RunFile(ScriptPath, script);
}

} // namespace

void CraftingMenuHud_Draw(bool *open)
{
    if (!*open)
    {
        return;
    }

    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
            viewport->WorkPos.y + viewport->WorkSize.y - 110.0f),
        ImGuiCond_FirstUseEver, ImVec2(0.0f, 1.0f));

    constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking;
    if (ImGui::Begin("Crafting##CraftingMenu", open, flags))
    {
        DrawOrnateWindowChrome(
            ImGui::GetWindowDrawList(), ImGui::GetWindowPos(), ImGui::GetWindowSize(),
            ThemePalette::BurnishedBrass, true, true, true);

        const bool running = ScriptManager_RunningFile(ScriptPath);
        ImGui::BeginDisabled(running || !AssistantWindow_IsAssistantInitialized());
        if (ImGui::Button("Mining", ImVec2(108.0f, 28.0f)))
        {
            StartGathering("\ngatherResource(\"mining\");\n");
        }
        ImGui::SameLine();
        if (ImGui::Button("Lumberjacking", ImVec2(108.0f, 28.0f)))
        {
            StartGathering("\ngatherResource(\"lumberjacking\");\n");
        }
        ImGui::EndDisabled();

        ImGui::BeginDisabled(!running);
        if (ImGui::Button("Stop", ImVec2(-FLT_MIN, 0.0f)))
        {
            ScriptManager_TerminateFile(ScriptPath);
        }
        ImGui::EndDisabled();
    }
    ImGui::End();
}

} // namespace hud
} // namespace xuoassist
