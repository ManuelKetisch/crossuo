// SPDX-License-Identifier: AGPL-3.0-or-later

#include "ModernSettingsHud.h"

#if defined(XUO_ASSISTANT)

#include <external/gfx/imgui/imgui.h>

#include "../core/modernconfig.h"

namespace xuoassist {
namespace hud {

namespace {

ModernSettingsRuntimeQueryFn s_RuntimeQueryFn = nullptr;

void ResolveFallbackRuntimeInfo(
    const ModernConfig &cfg, ModernSettingsRuntimeInfo &outInfo)
{
    outInfo = ModernSettingsRuntimeInfo();
    outInfo.isGpuBackend = false;
    outInfo.activeRendererTier = cfg.RendererTier;
    outInfo.tierBActive = false;
    outInfo.tierBVramBytes = 0ull;

    if (cfg.RendererTier == static_cast<int>(ModernRendererTier::TierB_Diorama))
    {
        outInfo.fellBack = true;
        outInfo.effectiveUpscalerName = "MMpx (GL3)";
        outInfo.upscalerStatusReason =
            "Tier B 3D PBR Diorama & Compute FSR 1.0 require SDL_GPU/Metal backend (XUO_RENDER=gpu)";
        return;
    }

    switch (cfg.UpscalerMode)
    {
        case static_cast<int>(ModernUpscalerMode::Off):
            outInfo.effectiveUpscalerName = "Native 1x";
            outInfo.upscalerStatusReason = "Upscaling disabled (native pixel output)";
            break;
        case static_cast<int>(ModernUpscalerMode::MMpx):
            outInfo.effectiveUpscalerName = "MMpx";
            outInfo.upscalerStatusReason = "Crisp pixel-art upscaling (respects Upscale Filter)";
            break;
        case static_cast<int>(ModernUpscalerMode::MetalFX):
            outInfo.fellBack = true;
            outInfo.effectiveUpscalerName = "MMpx";
            outInfo.upscalerStatusReason =
                "MetalFX disabled under ADR-006 Option B; Tier B uses pure-SDL_GPU FSR 1.0";
            break;
        case static_cast<int>(ModernUpscalerMode::FSR):
            outInfo.fellBack = true;
            outInfo.effectiveUpscalerName = "MMpx";
            outInfo.upscalerStatusReason =
                "Classic/Tier A auto-selects 1x pixel-art upscaling (FSR 1.0 active on Tier B)";
            break;
        case static_cast<int>(ModernUpscalerMode::DLSS):
            outInfo.fellBack = true;
            outInfo.effectiveUpscalerName = "MMpx";
            outInfo.upscalerStatusReason =
                "NVIDIA DLSS unavailable on macOS/Metal (falls back to FSR 1.0 on Tier B)";
            break;
        default:
            outInfo.effectiveUpscalerName = "MMpx";
            outInfo.upscalerStatusReason = "Crisp pixel-art upscaling";
            break;
    }
}

} // namespace

void ModernSettingsHud_SetRuntimeQueryFn(ModernSettingsRuntimeQueryFn fn)
{
    s_RuntimeQueryFn = fn;
}

void ModernSettingsHud_Reset()
{
    // Preserve s_RuntimeQueryFn (owned by renderer lifecycle); nothing transient to clear.
}

void ModernSettingsHud_Draw(bool *pOpen)
{
    if (pOpen == nullptr || !(*pOpen))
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
        ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - 16.0f, viewport->WorkPos.y + 52.0f),
        ImGuiCond_FirstUseEver,
        ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(360.0f, 0.0f), ImGuiCond_FirstUseEver);

    const ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoDocking |
                                   ImGuiWindowFlags_NoNav;

    if (ImGui::Begin("Modern Settings##ModernHudSettingsDrawer", pOpen, flags))
    {
        ModernConfig &cfg = g_ModernConfig;
        bool changed = false;

        ImGui::TextDisabled("Renderer Tier & Super-Resolution");
        static const char *const kRendererTierLabels[] = {
            "Classic (0)",
            "Tier A: HD-2D (1)",
            "Tier B: 3D PBR Diorama (2)"
        };
        int rendererTier = cfg.RendererTier;
        if (ImGui::Combo("Renderer Tier", &rendererTier, kRendererTierLabels, 3))
        {
            cfg.RendererTier = rendererTier;
            // Enabling Tier B from Classic visual preset switches cleanly into HD-2D Diorama
            // so the deferred PBR diorama pipeline becomes active immediately.
            if (cfg.RendererTier == static_cast<int>(ModernRendererTier::TierB_Diorama) &&
                cfg.VisualPreset == static_cast<int>(ModernVisualPreset::Classic))
            {
                cfg.VisualPreset = static_cast<int>(ModernVisualPreset::HD2D_Diorama);
            }
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip(
                "Live switch between Classic (0 B Tier B VRAM), Tier A HD-2D (0 B Tier B VRAM),\n"
                "and Tier B 3D PBR Diorama (Shadows, Froxel Fog, 100k Particles, Compute FSR 1.0).");
        }

        static const char *const kUpscalerModeLabels[] = {
            "Off (Native 1x)",
            "MMpx (Crisp Pixel Art)",
            "MetalFX -> FSR 1.0 (ADR-006)",
            "FSR 1.0 (Compute EASU+RCAS)",
            "DLSS (Unavailable on macOS)"
        };
        int upscalerMode = cfg.UpscalerMode;
        if (ImGui::Combo("Upscaler Mode", &upscalerMode, kUpscalerModeLabels, 5))
        {
            cfg.UpscalerMode = upscalerMode;
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip(
                "Classic/Tier A auto-select crisp 1x pixel-art upscaling.\n"
                "Tier B runs pure-SDL_GPU Compute FSR 1.0 (Pre-EASU AA + EASU + Conservative RCAS)\n"
                "with un-jittered output-resolution upright sprites.");
        }

        ModernSettingsRuntimeInfo rtInfo;
        if (s_RuntimeQueryFn != nullptr)
        {
            s_RuntimeQueryFn(&rtInfo);
        }
        else
        {
            ResolveFallbackRuntimeInfo(cfg, rtInfo);
        }

        ImGui::Text(
            "Effective Upscaler: %s%s",
            (rtInfo.effectiveUpscalerName != nullptr) ? rtInfo.effectiveUpscalerName : "MMpx",
            rtInfo.fellBack ? " (Fallback)" : "");
        if (rtInfo.upscalerStatusReason != nullptr && rtInfo.upscalerStatusReason[0] != '\0')
        {
            ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 332.0f);
            ImGui::TextDisabled("%s", rtInfo.upscalerStatusReason);
            ImGui::PopTextWrapPos();
        }
        if (rtInfo.isGpuBackend &&
            cfg.RendererTier == static_cast<int>(ModernRendererTier::TierB_Diorama))
        {
            const double vramMb = double(rtInfo.tierBVramBytes) / (1000.0 * 1000.0);
            ImGui::TextDisabled(
                "Tier B GPU Passes: %s (%.1f MB active)",
                rtInfo.tierBActive ? "Active" : "Standby (0.0 MB on menu)",
                vramMb);
        }

        ImGui::Separator();
        ImGui::TextDisabled("Visuals & Presentation");
        static const char *const kPresetLabels[] = {
            "Classic",
            "HD-2D Diorama",
            "Gothic Chiaroscuro"
        };
        int preset = cfg.VisualPreset;
        if (ImGui::Combo("Visual Preset", &preset, kPresetLabels, 3))
        {
            cfg.VisualPreset = preset;
            changed = true;
        }

        static const char *const kUpscaleLabels[] = {
            "Classic (Nearest)",
            "Sharp-Bilinear",
            "MMpx"
        };
        int upscale = cfg.UpscaleFilter;
        if (ImGui::Combo("Upscale Filter", &upscale, kUpscaleLabels, 3))
        {
            cfg.UpscaleFilter = upscale;
            changed = true;
        }

        if (ImGui::Checkbox("Depth of Field", &cfg.DoFEnabled))
        {
            changed = true;
        }
        int dofIntensity = cfg.DoFIntensity;
        if (ImGui::SliderInt("Depth of Field Intensity", &dofIntensity, 0, 100, "%d%%"))
        {
            cfg.DoFIntensity = dofIntensity;
            changed = true;
        }
        if (ImGui::Checkbox("Retina HiDPI (Restart Required)", &cfg.RetinaHiDpi))
        {
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Applies crisp HiDPI backing store on next client launch.");
        }

        ImGui::Separator();
        ImGui::TextDisabled("HUD, Camera & Feel");

        if (ImGui::Checkbox("Modern HUD", &cfg.ModernHudEnabled))
        {
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip(
                "Toggles the Modern Action Bar, Boss Bar, and Settings overlay.\n"
                "If X:UO Assist is disabled, re-enabling after turning off requires ModernConfig.ini.");
        }
        if (ImGui::Checkbox("Smooth Camera", &cfg.SmoothCamera))
        {
            changed = true;
        }
        if (ImGui::Checkbox("Modern Floating Combat Text", &cfg.ModernFct))
        {
            changed = true;
        }
        if (ImGui::Checkbox("Combat Micro-Shake", &cfg.MicroShake))
        {
            changed = true;
        }

        ImGui::Separator();
        ImGui::TextDisabled("Audio & Controls");

        if (ImGui::Checkbox("Spatial Audio", &cfg.SpatialAudio))
        {
            changed = true;
        }
        if (ImGui::Checkbox("WASD Movement", &cfg.WasdEnabled))
        {
            changed = true;
        }
        if (ImGui::Checkbox("Contextual Interact", &cfg.ContextualInteractEnabled))
        {
            changed = true;
        }

        ImGui::Separator();
        if (ImGui::Button("Reset Defaults"))
        {
            ModernConfig_ResetDefaults(cfg);
            changed = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Close"))
        {
            *pOpen = false;
        }

        if (changed)
        {
            ModernConfig_Sanitize(cfg);
            ModernConfig_SaveActive();
        }
    }
    ImGui::End();
}

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
