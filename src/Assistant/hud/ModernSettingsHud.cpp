// SPDX-License-Identifier: AGPL-3.0-or-later

#include "ModernSettingsHud.h"

#if defined(XUO_ASSISTANT)

#include <cstdio>
#include <external/gfx/imgui/imgui.h>

#include "../core/modernconfig.h"
#include "HudTheme.h"

namespace xuoassist {
namespace hud {

namespace {

ModernSettingsRuntimeQueryFn s_RuntimeQueryFn = nullptr;

void DrawOrnateSettingsTooltip(const char *text)
{
    if (text == nullptr || text[0] == '\0')
    {
        return;
    }
    ImGui::BeginTooltip();
    DrawOrnateTooltipPopupChrome(ImGui::GetWindowDrawList(), ThemePalette::BurnishedBrass);
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.0f);
    ImGui::TextColored(
        ImGui::ColorConvertU32ToFloat4(ThemePalette::WarmParchment), "%s", text);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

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
    ImGui::SetNextWindowSize(ImVec2(376.0f, 0.0f), ImGuiCond_FirstUseEver);

    const ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoDocking |
                                   ImGuiWindowFlags_NoNav;

    if (ImGui::Begin("Modern Settings##ModernHudSettingsDrawer", pOpen, flags))
    {
        DrawOrnateWindowChrome(
            ImGui::GetWindowDrawList(),
            ImGui::GetWindowPos(),
            ImGui::GetWindowSize(),
            ThemePalette::BurnishedBrass,
            true,
            true,
            true);

        ModernConfig &cfg = g_ModernConfig;
        bool changed = false;

        DrawOrnateSectionHeader("Renderer Tier & Super-Resolution", ThemePalette::FiligreeGold);
        static const char *const kRendererTierLabels[] = {
            "Classic (0)",
            "Tier A: HD-2D (1)",
            "Tier B: 3D PBR Diorama (2)"
        };
        int rendererTier = cfg.RendererTier;
        if (ImGui::Combo("Renderer Tier", &rendererTier, kRendererTierLabels, 3))
        {
            cfg.RendererTier = rendererTier;
            if (cfg.RendererTier == static_cast<int>(ModernRendererTier::Classic))
            {
                // Switching Renderer Tier to Classic disables HD-2D/Tier B presentation immediately.
                cfg.VisualPreset = static_cast<int>(ModernVisualPreset::Classic);
            }
            else if (cfg.VisualPreset == static_cast<int>(ModernVisualPreset::Classic))
            {
                // Enabling Tier A or Tier B from Classic immediately activates HD-2D presentation
                // so the change takes visible effect on the first click.
                cfg.VisualPreset = static_cast<int>(ModernVisualPreset::HD2D_Diorama);
            }
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            DrawOrnateSettingsTooltip(
                "Live switch between Classic (0 B Tier B VRAM), Tier A HD-2D (0 B Tier B VRAM),\n"
                "and Tier B 3D PBR Diorama (Shadows, Froxel Fog, 100k Particles, Compute FSR 1.0).");
        }

        static const char *const kUpscalerModeLabels[] = {
            "Off (Native / Nearest)",
            "MMpx (Pixel-Art Edge 2x)",
            "MetalFX (Fallback -> FSR 1.0)",
            "FSR 1.0 (Pre-AA + EASU + RCAS)",
            "DLSS (Fallback -> FSR 1.0)"
        };
        const bool isClassicTier =
            (cfg.RendererTier == static_cast<int>(ModernRendererTier::Classic));
        const bool isTierB =
            (cfg.RendererTier == static_cast<int>(ModernRendererTier::TierB_Diorama));
        int upscalerMode = cfg.UpscalerMode;
        ImGui::BeginDisabled(!isTierB);
        if (ImGui::Combo("Upscaler Mode", &upscalerMode, kUpscalerModeLabels, 5))
        {
            cfg.UpscalerMode = upscalerMode;
            changed = true;
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        {
            DrawOrnateSettingsTooltip(
                "Active live on Tier B (3D PBR Diorama on Metal - switches immediately):\n"
                "  Off     = Raw Native / Nearest (0 MB upscaler VRAM)\n"
                "  MMpx    = PBR-aware 2x diagonal pixel-art edge reconstruction\n"
                "  FSR 1.0 = Compute Pre-AA + EASU + RCAS (Native AA + RCAS at 1:1 physical)\n"
                "  MetalFX / DLSS fall back to FSR 1.0 on macOS (ADR-006 Option B).\n"
                "On Tier A: HD-2D, use the Upscale Filter dropdown below.");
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

        ImDrawList *winDl = ImGui::GetWindowDrawList();
        const float wrapWidth = 344.0f;

        if (isClassicTier || (rtInfo.isGpuBackend && !rtInfo.hd2dActive))
        {
            const ImVec2 badgePos = ImGui::GetCursorScreenPos();
            const ImVec2 badgeSz = DrawOrnateBadge(
                winDl,
                badgePos,
                "Classic Direct",
                ThemePalette::AgedBronzeDim,
                ThemePalette::WarmParchment);
            ImGui::Dummy(ImVec2(badgeSz.x, badgeSz.y + 2.0f));
            ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + wrapWidth);
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(ThemePalette::MutedAshText),
                "Classic draws directly to the swapchain (switch to Tier A or Tier B to use upscalers).");
            ImGui::PopTextWrapPos();
        }
        else
        {
            const char *activeLabel =
                (rtInfo.activeUpscalerPassName != nullptr &&
                 rtInfo.activeUpscalerPassName[0] != '\0')
                    ? rtInfo.activeUpscalerPassName
                    : ((rtInfo.effectiveUpscalerName != nullptr) ? rtInfo.effectiveUpscalerName
                                                                 : "MMpx");
            char badgeBuf[96];
            std::snprintf(
                badgeBuf,
                sizeof(badgeBuf),
                "%s%s",
                activeLabel,
                (isTierB && rtInfo.fellBack) ? " (Fallback)" : "");
            const ImU32 badgeAccent =
                (isTierB && rtInfo.fellBack)
                    ? ThemePalette::WarmAmberAccent
                    : ((isTierB && cfg.UpscalerMode == static_cast<int>(ModernUpscalerMode::Off))
                           ? ThemePalette::AgedBronze
                           : ThemePalette::EmeraldAccent);

            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(ThemePalette::WarmParchment), "Active Pass:");
            ImGui::SameLine(0.0f, 6.0f);
            const ImVec2 badgePos = ImGui::GetCursorScreenPos();
            const ImVec2 badgeSz = DrawOrnateBadge(
                winDl, badgePos, badgeBuf, badgeAccent, ThemePalette::IvoryTitle);
            ImGui::Dummy(ImVec2(badgeSz.x, badgeSz.y + 2.0f));

            if (rtInfo.sceneWidth > 0u && rtInfo.sceneHeight > 0u && rtInfo.outputWidth > 0u &&
                rtInfo.outputHeight > 0u)
            {
                const float scaleX = float(rtInfo.outputWidth) / float(rtInfo.sceneWidth);
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(ThemePalette::StatValueGold),
                    "Viewport: %ux%u -> %ux%u (%.2fx)",
                    rtInfo.sceneWidth,
                    rtInfo.sceneHeight,
                    rtInfo.outputWidth,
                    rtInfo.outputHeight,
                    scaleX);
                if (isTierB && rtInfo.sceneWidth == rtInfo.outputWidth &&
                    rtInfo.sceneHeight == rtInfo.outputHeight)
                {
                    ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + wrapWidth);
                    ImGui::TextColored(
                        ImGui::ColorConvertU32ToFloat4(ThemePalette::MutedAshText),
                        cfg.RetinaHiDpi
                            ? "Native physical resolution active (FSR 1.0 runs Native AA + RCAS; "
                              "MMpx runs 2x pixel-art reconstruction)."
                            : "1:1 native backing store: enable Retina HiDPI for 2x spatial scaling "
                              "(FSR 1.0 runs 1:1 Native AA + RCAS).");
                    ImGui::PopTextWrapPos();
                }
            }
            if (isTierB && rtInfo.fellBack)
            {
                ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + wrapWidth);
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(ThemePalette::WarmAmberAccent),
                    "Note: %s (output matches FSR 1.0).",
                    (rtInfo.upscalerStatusReason != nullptr && rtInfo.upscalerStatusReason[0] != '\0')
                        ? rtInfo.upscalerStatusReason
                        : "Falling back to pure-SDL_GPU FSR 1.0");
                ImGui::PopTextWrapPos();
            }
            else if (rtInfo.upscalerStatusReason != nullptr && rtInfo.upscalerStatusReason[0] != '\0')
            {
                ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + wrapWidth);
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(ThemePalette::MutedAshText),
                    "%s",
                    rtInfo.upscalerStatusReason);
                ImGui::PopTextWrapPos();
            }
        }
        if (rtInfo.isGpuBackend && isTierB)
        {
            const double vramMb = double(rtInfo.tierBVramBytes) / (1000.0 * 1000.0);
            const double upVramMb = double(rtInfo.tierBUpscalerVramBytes) / (1000.0 * 1000.0);
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(ThemePalette::MutedAshText),
                "Tier B GPU Passes: %s (%.1f MB | Upscaler %.1f MB)",
                rtInfo.tierBActive ? "Active" : "Standby (0.0 MB on menu)",
                vramMb,
                upVramMb);
        }

        OrnateSeparator(ThemePalette::BurnishedBrass, 6.0f);
        DrawOrnateSectionHeader("Visuals & Presentation", ThemePalette::FiligreeGold);
        static const char *const kPresetLabels[] = {
            "Classic",
            "HD-2D Diorama",
            "Gothic Chiaroscuro"
        };
        int preset = cfg.VisualPreset;
        if (ImGui::Combo("Visual Preset", &preset, kPresetLabels, 3))
        {
            cfg.VisualPreset = preset;
            if (cfg.VisualPreset == static_cast<int>(ModernVisualPreset::Classic))
            {
                cfg.RendererTier = static_cast<int>(ModernRendererTier::Classic);
            }
            else if (cfg.RendererTier == static_cast<int>(ModernRendererTier::Classic))
            {
                cfg.RendererTier = static_cast<int>(ModernRendererTier::TierA_HD2D);
            }
            changed = true;
        }

        static const char *const kUpscaleLabels[] = {
            "Classic (Nearest)",
            "Sharp-Bilinear",
            "MMpx"
        };
        const bool upscaleFilterActive =
            !isClassicTier && !(isTierB && rtInfo.isGpuBackend);
        int upscale = cfg.UpscaleFilter;
        ImGui::BeginDisabled(!upscaleFilterActive);
        if (ImGui::Combo("Upscale Filter", &upscale, kUpscaleLabels, 3))
        {
            cfg.UpscaleFilter = upscale;
            changed = true;
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        {
            DrawOrnateSettingsTooltip(
                "Active on Tier A: HD-2D (Nearest = crisp 2x2 blocks, Sharp-Bilinear = smooth anti-aliased edges,\n"
                "MMpx = 2x diagonal pixel-art reconstruction). On Tier B, Upscaler Mode above controls upscaling.");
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
            DrawOrnateSettingsTooltip("Applies crisp HiDPI backing store on next client launch.");
        }

        OrnateSeparator(ThemePalette::BurnishedBrass, 6.0f);
        DrawOrnateSectionHeader("HUD, Camera & Feel", ThemePalette::FiligreeGold);

        if (ImGui::Checkbox("Modern HUD", &cfg.ModernHudEnabled))
        {
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            DrawOrnateSettingsTooltip(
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

        OrnateSeparator(ThemePalette::BurnishedBrass, 6.0f);
        DrawOrnateSectionHeader("Audio & Controls", ThemePalette::FiligreeGold);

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

        OrnateSeparator(ThemePalette::BurnishedBrass, 6.0f);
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
