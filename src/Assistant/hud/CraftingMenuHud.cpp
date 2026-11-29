// SPDX-License-Identifier: AGPL-3.0-or-later

#include "CraftingMenuHud.h"

#include <cfloat>
#include <external/gfx/imgui/imgui.h>

#include "HudTheme.h"
#include "TextEngine/GameConsole.h"
#include "asset_GatherResource_js.h"
#include "asset_HarvestRoute_js.h"
#include "asset_SmeltBackpack_js.h"
#include "Walker/PathFinder.h"
#include "../AssistantWindow.h"
#include "../script/scripthandle.h"

namespace xuoassist {
namespace hud {

namespace {

constexpr const char *GatherScriptPath = "builtin/GatherResource.js";
constexpr const char *MineRouteScriptPath = "builtin/HarvestRoute/Mine.js";
constexpr const char *LumberRouteScriptPath = "builtin/HarvestRoute/Lumber.js";
constexpr const char *SmeltScriptPath = "builtin/SmeltBackpack.js";

void StartGathering(const char *entryPoint)
{
    astr_t script(reinterpret_cast<const char *>(GatherResource_js), GatherResource_js_size);
    script += entryPoint;
    ScriptManager_Get()->RunFile(GatherScriptPath, script);
}

void StartRoute(bool lumber)
{
    astr_t script(reinterpret_cast<const char *>(HarvestRoute_js), HarvestRoute_js_size);
    script += lumber ? "\nstartHarvestRoute(true);\n" : "\nstartHarvestRoute(false);\n";
    ScriptManager_Get()->RunFile(lumber ? LumberRouteScriptPath : MineRouteScriptPath, script);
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

        const bool smelting = ScriptManager_RunningFile(SmeltScriptPath);
        const bool miningRoute = ScriptManager_RunningFile(MineRouteScriptPath);
        const bool lumberRoute = ScriptManager_RunningFile(LumberRouteScriptPath);
        const bool running = ScriptManager_RunningFile(GatherScriptPath) || miningRoute || lumberRoute || smelting;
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
        if (ImGui::Button("Mine Route", ImVec2(108.0f, 28.0f)))
        {
            StartRoute(false);
        }
        ImGui::SameLine();
        if (ImGui::Button("Lumber Route", ImVec2(108.0f, 28.0f)))
        {
            StartRoute(true);
        }
        if (ImGui::Button("Smelt Ore", ImVec2(-FLT_MIN, 28.0f)))
        {
            ScriptManager_Get()->RunFile(SmeltScriptPath,
                astr_t(reinterpret_cast<const char *>(SmeltBackpack_js), SmeltBackpack_js_size));
        }
        ImGui::EndDisabled();

        ImGui::BeginDisabled(!running);
        if (ImGui::Button("Stop", ImVec2(-FLT_MIN, 0.0f)))
        {
            ScriptManager_TerminateFile(GatherScriptPath);
            if (miningRoute || lumberRoute)
            {
                ScriptManager_TerminateFile(lumberRoute ? LumberRouteScriptPath : MineRouteScriptPath);
                g_PathFinder.StopAutoWalk();
                SendConsoleText(lumberRoute ? L"[StopLumberRoute" : L"[StopMineRoute");
            }
            if (smelting)
            {
                ScriptManager_TerminateFile(SmeltScriptPath);
                SendConsoleText(L"[StopSmelting");
            }
        }
        ImGui::EndDisabled();
    }
    ImGui::End();
}

} // namespace hud
} // namespace xuoassist
