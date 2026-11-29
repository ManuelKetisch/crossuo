// SPDX-License-Identifier: AGPL-3.0-or-later

#include "ModernHudHost.h"

#if defined(XUO_ASSISTANT)

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <string>
#include <vector>

#include <external/gfx/imgui/imgui.h>
#include <xuocore/text_parser.h>

#include "core/modernconfig.h"
#include "core/world.h"
#include "hud/ActionBarHud.h"
#include "hud/BossBarHud.h"
#include "hud/CompanionHud.h"
#include "hud/CraftingMenuHud.h"
#include "hud/CorpseLootHud.h"
#include "hud/GridInventoryHud.h"
#include "hud/HudTheme.h"
#include "hud/InstanceHud.h"
#include "hud/ItemTooltipHud.h"
#include "hud/ModernSettingsHud.h"
#include "hud/StashTabsHud.h"
#include "managers/assmap.h"
#include "script/scriptstate.h"
#include "ui/mapwindow.h"
#include "CrossUO.h"
#include "Globals.h"
#include "GameObjects/GameCharacter.h"
#include "GameObjects/GamePlayer.h"
#include "GameObjects/GameWorld.h"
#include "Managers/AnimationManager.h"
#include "TextEngine/CombatTextManager.h"
#include "TextEngine/EntryText.h"
#include "TextEngine/GameConsole.h"
#include "Utility/TextFileWriter.h"

namespace {

struct RegisteredPanel
{
    std::string Id;
    ModernHudDrawFn DrawFn = nullptr;
};

std::vector<RegisteredPanel> s_Panels;
bool s_SettingsDrawerOpen = false;
bool s_CraftingMenuOpen = false;

enum DesktopWindow
{
    DesktopAtlas = 1 << 0,
    DesktopInventory = 1 << 1,
    DesktopCrafting = 1 << 2,
    DesktopModernSettings = 1 << 3
};

int OpenDesktopWindows()
{
    return (xuoassist::g_AssistantMapOpen ? DesktopAtlas : 0) |
           (xuoassist::hud::GridInventoryHud_IsOpen() ? DesktopInventory : 0) |
           (s_CraftingMenuOpen ? DesktopCrafting : 0) |
           (s_SettingsDrawerOpen ? DesktopModernSettings : 0);
}

int s_ObservedDesktopWindows = 0;

void DrawModernQuickToolbar()
{
    if (g_Player == nullptr)
    {
        return;
    }
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    if (viewport == nullptr)
    {
        return;
    }

    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - 16.0f, viewport->WorkPos.y + 12.0f),
        ImGuiCond_Always,
        ImVec2(1.0f, 0.0f));

    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar |
                                   ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoDocking |
                                   ImGuiWindowFlags_NoNav;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f, 4.0f));
    if (ImGui::Begin("##ModernHudQuickToolbar", nullptr, flags))
    {
        const bool invOpen = xuoassist::hud::GridInventoryHud_IsOpen();
        if (ImGui::SmallButton(invOpen ? "Inventory [-]" : "Inventory"))
        {
            xuoassist::hud::GridInventoryHud_Toggle();
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Toggle Grid Inventory (Alt+B)");
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

void DrawModernCombatText()
{
    if (!xuoassist::g_ModernConfig.ModernFct || g_GameState != GS_GAME || g_World == nullptr)
    {
        return;
    }
    if (ImGui::GetCurrentContext() == nullptr || !g_CombatTextManager.HasLastFrameViewport())
    {
        return;
    }

    g_CombatTextManager.PruneExpired(g_Ticks);
    const size_t entryCount = g_CombatTextManager.GetEntryCount();
    if (entryCount == 0u)
    {
        return;
    }

    const CombatTextViewport vp = g_CombatTextManager.GetLastFrameViewport();
    if (vp.WinWidth <= 0.0f || vp.WinHeight <= 0.0f)
    {
        return;
    }

    ImGuiViewport *viewport = ImGui::GetMainViewport();
    if (viewport == nullptr)
    {
        return;
    }

    ImDrawList *dl = ImGui::GetForegroundDrawList(viewport);
    if (dl == nullptr)
    {
        return;
    }

    ImFont *font = ImGui::GetFont();
    const float baseFontSize = ImGui::GetFontSize();
    const bool smoothCam = xuoassist::g_ModernConfig.SmoothCamera;

    dl->PushClipRect(
        ImVec2(viewport->Pos.x + vp.WinPosX, viewport->Pos.y + vp.WinPosY),
        ImVec2(
            viewport->Pos.x + vp.WinPosX + vp.WinWidth,
            viewport->Pos.y + vp.WinPosY + vp.WinHeight),
        true);

    for (size_t i = 0; i < entryCount; ++i)
    {
        const CombatTextEntry &entry = g_CombatTextManager.GetEntry(i);
        const CombatTextSample sample = CCombatTextManager::SampleEntry(entry, g_Ticks);
        if (sample.Expired || sample.Alpha <= 0.01f || entry.Label[0] == '\0')
        {
            continue;
        }

        float anchorX = entry.AnchorWorldDrawX;
        float anchorY = entry.AnchorWorldDrawY;
        bool hasAnchor = entry.HasAnchorWorldDraw;

        if (entry.TargetSerial != 0u)
        {
            CGameCharacter *character = g_World->FindWorldCharacter(entry.TargetSerial);
            if (character != nullptr)
            {
                const AnimationState anim = { character->GetGraphicForAnimation(), 0, 0 };
                const auto dims = g_AnimationManager.GetAnimationDimensions(
                    character->AnimIndex, anim, character->IsMounted(), character->IsCorpse());
                if (smoothCam)
                {
                    anchorX = static_cast<float>(character->DrawX) + character->FloatOffsetX;
                    anchorY = static_cast<float>(character->DrawY) + character->FloatOffsetY -
                              (character->FloatOffsetZ +
                               static_cast<float>(dims.Height + dims.CenterY));
                }
                else
                {
                    anchorX = static_cast<float>(character->DrawX + character->OffsetX);
                    anchorY = static_cast<float>(
                        character->DrawY + character->OffsetY -
                        (character->OffsetZ + dims.Height + dims.CenterY));
                }
                g_CombatTextManager.UpdateAnchorForSerial(entry.TargetSerial, anchorX, anchorY);
                hasAnchor = true;
            }
        }

        if (!hasAnchor)
        {
            continue;
        }

        float screenX = 0.0f;
        float screenY = 0.0f;
        if (!CCombatTextManager::ProjectWorldDrawToScreen(
                anchorX, anchorY, vp, screenX, screenY))
        {
            continue;
        }

        const float drawX = screenX + sample.OffsetX;
        const float drawY = screenY + sample.OffsetY;
        if (!CCombatTextManager::IsInsideViewport(drawX, drawY, vp, 48.0f))
        {
            continue;
        }

        const float fontSize = baseFontSize * 1.15f * sample.Scale;
        const ImVec2 textSize =
            (font != nullptr) ? font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, entry.Label)
                              : ImGui::CalcTextSize(entry.Label);
        const ImVec2 pos(
            std::floor(viewport->Pos.x + drawX - textSize.x * 0.5f + 0.5f),
            std::floor(viewport->Pos.y + drawY - textSize.y * 0.5f + 0.5f));

        const CombatTextColor col = CCombatTextManager::ResolveColor(
            entry.Kind, entry.Element, entry.IsIncomingPlayerHit);
        const uint8_t alphaByte =
            static_cast<uint8_t>(std::min(255.0f, std::max(0.0f, sample.Alpha * 255.0f)));
        const uint8_t outlineAlpha =
            static_cast<uint8_t>(std::min(235.0f, std::max(0.0f, sample.Alpha * 235.0f)));
        const ImU32 textCol = IM_COL32(col.R, col.G, col.B, alphaByte);
        const ImU32 outlineCol = IM_COL32(8, 6, 8, outlineAlpha);

        dl->AddText(font, fontSize, ImVec2(pos.x + 1.5f, pos.y + 1.5f), outlineCol, entry.Label);
        dl->AddText(font, fontSize, ImVec2(pos.x - 1.0f, pos.y), outlineCol, entry.Label);
        dl->AddText(font, fontSize, ImVec2(pos.x + 1.0f, pos.y), outlineCol, entry.Label);
        dl->AddText(font, fontSize, ImVec2(pos.x, pos.y - 1.0f), outlineCol, entry.Label);
        dl->AddText(font, fontSize, ImVec2(pos.x, pos.y + 1.0f), outlineCol, entry.Label);
        dl->AddText(font, fontSize, pos, textCol, entry.Label);
    }

    dl->PopClipRect();
}

} // namespace

bool ModernHud_IsActive()
{
    return xuoassist::g_ModernConfig.ModernHudEnabled;
}

bool ModernHud_WantsMouse()
{
    if (!ModernHud_IsActive() || ImGui::GetCurrentContext() == nullptr)
    {
        return false;
    }
    return ImGui::GetIO().WantCaptureMouse;
}

bool ModernHud_WantsKeyboard()
{
    if (!ModernHud_IsActive() || ImGui::GetCurrentContext() == nullptr)
    {
        return false;
    }
    return ImGui::GetIO().WantTextInput;
}

void ModernHud_RegisterPanel(const char *id, ModernHudDrawFn drawFn)
{
    if (id == nullptr || id[0] == '\0' || drawFn == nullptr)
    {
        return;
    }
    for (size_t i = 0; i < s_Panels.size(); ++i)
    {
        if (s_Panels[i].Id == id)
        {
            s_Panels[i].DrawFn = drawFn;
            return;
        }
    }
    RegisteredPanel entry;
    entry.Id = id;
    entry.DrawFn = drawFn;
    s_Panels.push_back(entry);
}

void ModernHud_UnregisterPanel(const char *id)
{
    if (id == nullptr || id[0] == '\0')
    {
        return;
    }
    for (size_t i = 0; i < s_Panels.size(); ++i)
    {
        if (s_Panels[i].Id == id)
        {
            s_Panels.erase(s_Panels.begin() + static_cast<ptrdiff_t>(i));
            return;
        }
    }
}

void ModernHud_OpenCraftingMenu()
{
    if (ModernHud_IsActive())
    {
        s_CraftingMenuOpen = true;
    }
    else
    {
        g_Game.CreateTextMessage(TT_SYSTEM, 0, 3, 0, "Enable the Modern HUD to open Crafting.");
    }
}

void ModernHud_LoadDesktopWindows(const fs_path &path)
{
    int windows = 0;
    if (fs_path_exists(path))
    {
        TextFileParser file(path, "=", "#;", "");
        while (!file.IsEOF())
        {
            const auto tokens = file.ReadTokens();
            if (tokens.size() == 2 && tokens[0] == "OpenAssistantWindows")
            {
                windows = str_to_int(tokens[1]);
                break;
            }
        }
    }

    xuoassist::g_AssistantMapOpen = (windows & DesktopAtlas) != 0 || xuoassist::g_MapSettings.ShowOnLogin;
    xuoassist::hud::GridInventoryHud_SetOpen((windows & DesktopInventory) != 0);
    s_CraftingMenuOpen = (windows & DesktopCrafting) != 0;
    s_SettingsDrawerOpen = (windows & DesktopModernSettings) != 0;
    s_ObservedDesktopWindows = OpenDesktopWindows();
}

void ModernHud_SaveDesktopWindows(TextFileWriter &writer)
{
    writer.WriteRaw("[assistant_windows]");
    writer.WriteInt("OpenAssistantWindows", OpenDesktopWindows());
}

void ModernHud_TrackDesktopWindows()
{
    const int windows = OpenDesktopWindows();
    if (windows != s_ObservedDesktopWindows)
    {
        s_ObservedDesktopWindows = windows;
        g_Game.RequestDesktopSave();
    }
}

void ModernHud_Draw()
{
    if (!ModernHud_IsActive() || ImGui::GetCurrentContext() == nullptr)
    {
        return;
    }

    // Hotkey Ctrl+Shift+M toggles the inline Modern Settings drawer live,
    // ignoring presses while typing in an ImGui field or UO gump text entry.
    const ImGuiIO &io = ImGui::GetIO();
    const bool gumpTextActive = (g_EntryPointer != nullptr && g_EntryPointer != &g_GameConsole);
    if (io.KeyCtrl && io.KeyShift && !io.WantTextInput && !gumpTextActive &&
        ImGui::IsKeyPressed(ImGuiKey_M, false))
    {
        s_SettingsDrawerOpen = !s_SettingsDrawerOpen;
    }

    // Hotkey Alt+B toggles the opt-in Grid Inventory panel while in gameplay.
    if (io.KeyAlt && !io.KeyCtrl && !io.KeyShift && !io.WantTextInput && !gumpTextActive &&
        g_GameState == GS_GAME && g_Player != nullptr && ImGui::IsKeyPressed(ImGuiKey_B, false))
    {
        xuoassist::hud::GridInventoryHud_Toggle();
    }

    // Push Dark Gothic Modern HUD theme strictly around Modern HUD surfaces;
    // ThemeGuard restores the previous ImGuiStyle on scope exit so Assistant
    // windows and AssetViewer are completely untouched.
    xuoassist::hud::ThemeGuard themeGuard;

    xuoassist::hud::BossBarHud_Draw();
    xuoassist::hud::ActionBarHud_Draw(&s_SettingsDrawerOpen, s_CraftingMenuOpen);
    xuoassist::hud::ModernSettingsHud_Draw(&s_SettingsDrawerOpen);

    if (g_Player != nullptr)
    {
        xuoassist::hud::CraftingMenuHud_Draw(&s_CraftingMenuOpen);
        DrawModernQuickToolbar();
        xuoassist::hud::CompanionHud_Draw();
        xuoassist::hud::GridInventoryHud_Draw();
        xuoassist::hud::CorpseLootHud_Draw();
        xuoassist::hud::StashTabsHud_Draw();
        xuoassist::hud::InstanceHud_Draw();
    }

    for (size_t i = 0; i < s_Panels.size(); ++i)
    {
        if (s_Panels[i].DrawFn != nullptr)
        {
            s_Panels[i].DrawFn();
        }
    }

    if (g_Player != nullptr)
    {
        DrawModernCombatText();
        xuoassist::hud::ItemTooltipHud_Draw();
        xuoassist::hud::GridInventoryHud_DrawCursorOverlay();
    }
}

void ModernHud_Shutdown()
{
    s_SettingsDrawerOpen = false;
    s_CraftingMenuOpen = false;
    g_CombatTextManager.Clear(false);
    xuoassist::hud::ActionBarHud_Reset();
    xuoassist::hud::BossBarHud_Reset();
    xuoassist::hud::CompanionHud_Reset();
    xuoassist::hud::GridInventoryHud_Reset();
    xuoassist::hud::CorpseLootHud_Reset();
    xuoassist::hud::StashTabsHud_Reset();
    xuoassist::hud::ItemTooltipHud_Reset();
    xuoassist::hud::InstanceHud_Reset();
    xuoassist::hud::ModernSettingsHud_Reset();
    if (g_World == nullptr || (g_GameState != GS_GAME && g_GameState != GS_GAME_BLOCKED))
    {
        xuoassist::ScriptBuffs_Clear();
    }
}

#endif // XUO_ASSISTANT
