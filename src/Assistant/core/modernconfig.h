// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <string>

namespace xuoassist {

enum class ModernVisualPreset : int
{
    Classic = 0,
    HD2D_Diorama = 1,
    Gothic_Chiaroscuro = 2,
};

enum class ModernUpscaleFilter : int
{
    Nearest = 0,
    SharpBilinear = 1,
    MMpx = 2,
};

enum class ModernRendererTier : int
{
    Classic = 0,
    TierA_HD2D = 1,
    TierB_Diorama = 2,
};

enum class ModernUpscalerMode : int
{
    Off = 0,
    MMpx = 1,
    MetalFX = 2,
    FSR = 3,
    DLSS = 4,
};

// Centralized opt-in modernization configuration (12 locked base fields + 2 MOD-039 Tier B fields).
// Defaults preserve 100% classic CrossUO visual, HUD, camera, audio, and input behavior.
struct ModernConfig
{
    bool ModernHudEnabled = false;
    int VisualPreset = static_cast<int>(ModernVisualPreset::Classic);
    bool DoFEnabled = false;
    int DoFIntensity = 0; // 0..100 percent
    int UpscaleFilter = static_cast<int>(ModernUpscaleFilter::Nearest);
    bool RetinaHiDpi = false;
    bool SmoothCamera = false;
    bool ModernFct = false;
    bool MicroShake = false;
    bool SpatialAudio = false;
    bool WasdEnabled = false;
    bool ContextualInteractEnabled = false;
    int RendererTier = static_cast<int>(ModernRendererTier::Classic); // 0=Classic, 1=TierA_HD2D, 2=TierB_Diorama
    int UpscalerMode = static_cast<int>(ModernUpscalerMode::MMpx);    // 0=Off, 1=MMpx, 2=MetalFX, 3=FSR, 4=DLSS
};

void ModernConfig_ResetDefaults(ModernConfig &cfg);
void ModernConfig_Sanitize(ModernConfig &cfg);

// Derives the ModernConfig INI path from the active global config path:
// - explicitConfigArg == false (default crossuo.cfg): "<dir>/ModernConfig.ini"
// - explicitConfigArg == true  (--config <profile>.cfg): "<dir>/<profile>_modern.ini"
std::string ModernConfig_DerivePath(const std::string &globalConfigPath, bool explicitConfigArg);

// Pure C++14 stdlib INI parse/serialize helpers (no exceptions, no CrossUO deps).
bool ModernConfig_ParseIni(const std::string &text, ModernConfig &cfg);
std::string ModernConfig_SerializeIni(const ModernConfig &cfg);

bool ModernConfig_LoadFromFile(const std::string &path, ModernConfig &cfg);
bool ModernConfig_SaveToFile(const std::string &path, const ModernConfig &cfg);

extern ModernConfig g_ModernConfig;

void ModernConfig_SetActivePath(const std::string &path);
const std::string &ModernConfig_GetActivePath();
bool ModernConfig_LoadActive();
bool ModernConfig_SaveActive();

} // namespace xuoassist
