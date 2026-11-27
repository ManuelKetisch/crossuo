// SPDX-License-Identifier: AGPL-3.0-or-later

#include "modernconfig.h"

#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace xuoassist {

ModernConfig g_ModernConfig;

namespace {

std::string s_ActivePath;

std::string Trim(const std::string &s)
{
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start])) != 0)
    {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1])) != 0)
    {
        --end;
    }
    return s.substr(start, end - start);
}

std::string ToLower(const std::string &s)
{
    std::string out = s;
    for (size_t i = 0; i < out.size(); ++i)
    {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[i])));
    }
    return out;
}

bool ParseBool(const std::string &value, bool fallback)
{
    const std::string v = ToLower(Trim(value));
    if (v == "1" || v == "true" || v == "yes" || v == "on")
    {
        return true;
    }
    if (v == "0" || v == "false" || v == "no" || v == "off")
    {
        return false;
    }
    return fallback;
}

bool ParseIntNoThrow(const std::string &value, int &out)
{
    std::string v = Trim(value);
    if (!v.empty() && v.back() == '%')
    {
        v.pop_back();
        v = Trim(v);
    }
    if (v.empty())
    {
        return false;
    }
    char *endPtr = nullptr;
    const long parsed = std::strtol(v.c_str(), &endPtr, 10);
    if (endPtr == v.c_str() || *endPtr != '\0')
    {
        return false;
    }
    out = static_cast<int>(parsed);
    return true;
}

int ParseVisualPreset(const std::string &value, int fallback)
{
    int numeric = 0;
    if (ParseIntNoThrow(value, numeric))
    {
        return numeric;
    }
    const std::string v = ToLower(Trim(value));
    if (v == "classic")
    {
        return static_cast<int>(ModernVisualPreset::Classic);
    }
    if (v == "hd2d_diorama" || v == "hd2d" || v == "diorama")
    {
        return static_cast<int>(ModernVisualPreset::HD2D_Diorama);
    }
    if (v == "gothic_chiaroscuro" || v == "gothic" || v == "chiaroscuro")
    {
        return static_cast<int>(ModernVisualPreset::Gothic_Chiaroscuro);
    }
    return fallback;
}

int ParseUpscaleFilter(const std::string &value, int fallback)
{
    int numeric = 0;
    if (ParseIntNoThrow(value, numeric))
    {
        return numeric;
    }
    const std::string v = ToLower(Trim(value));
    if (v == "nearest" || v == "classic")
    {
        return static_cast<int>(ModernUpscaleFilter::Nearest);
    }
    if (v == "sharpbilinear" || v == "sharp_bilinear" || v == "sharp-bilinear")
    {
        return static_cast<int>(ModernUpscaleFilter::SharpBilinear);
    }
    if (v == "mmpx")
    {
        return static_cast<int>(ModernUpscaleFilter::MMpx);
    }
    return fallback;
}

int ParseRendererTier(const std::string &value, int fallback)
{
    int numeric = 0;
    if (ParseIntNoThrow(value, numeric))
    {
        return numeric;
    }
    const std::string v = ToLower(Trim(value));
    if (v == "classic")
    {
        return static_cast<int>(ModernRendererTier::Classic);
    }
    if (v == "tiera" || v == "tier_a" || v == "tiera_hd2d" || v == "hd2d")
    {
        return static_cast<int>(ModernRendererTier::TierA_HD2D);
    }
    if (v == "tierb" || v == "tier_b" || v == "tierb_diorama" || v == "diorama")
    {
        return static_cast<int>(ModernRendererTier::TierB_Diorama);
    }
    return fallback;
}

int ParseUpscalerMode(const std::string &value, int fallback)
{
    int numeric = 0;
    if (ParseIntNoThrow(value, numeric))
    {
        return numeric;
    }
    const std::string v = ToLower(Trim(value));
    if (v == "off" || v == "none")
    {
        return static_cast<int>(ModernUpscalerMode::Off);
    }
    if (v == "mmpx")
    {
        return static_cast<int>(ModernUpscalerMode::MMpx);
    }
    if (v == "metalfx" || v == "metal_fx")
    {
        return static_cast<int>(ModernUpscalerMode::MetalFX);
    }
    if (v == "fsr" || v == "fsr1")
    {
        return static_cast<int>(ModernUpscalerMode::FSR);
    }
    if (v == "dlss")
    {
        return static_cast<int>(ModernUpscalerMode::DLSS);
    }
    return fallback;
}

int ClampInt(int value, int lo, int hi)
{
    if (value < lo)
    {
        return lo;
    }
    if (value > hi)
    {
        return hi;
    }
    return value;
}

} // namespace

void ModernConfig_ResetDefaults(ModernConfig &cfg)
{
    cfg = ModernConfig();
}

void ModernConfig_Sanitize(ModernConfig &cfg)
{
    cfg.VisualPreset = ClampInt(
        cfg.VisualPreset,
        static_cast<int>(ModernVisualPreset::Classic),
        static_cast<int>(ModernVisualPreset::Gothic_Chiaroscuro));
    cfg.DoFIntensity = ClampInt(cfg.DoFIntensity, 0, 100);
    cfg.UpscaleFilter = ClampInt(
        cfg.UpscaleFilter,
        static_cast<int>(ModernUpscaleFilter::Nearest),
        static_cast<int>(ModernUpscaleFilter::MMpx));
    cfg.RendererTier = ClampInt(
        cfg.RendererTier,
        static_cast<int>(ModernRendererTier::Classic),
        static_cast<int>(ModernRendererTier::TierB_Diorama));
    cfg.UpscalerMode = ClampInt(
        cfg.UpscalerMode,
        static_cast<int>(ModernUpscalerMode::Off),
        static_cast<int>(ModernUpscalerMode::DLSS));
}

std::string ModernConfig_DerivePath(const std::string &globalConfigPath, bool explicitConfigArg)
{
    if (globalConfigPath.empty())
    {
        return "ModernConfig.ini";
    }

    const size_t slashPos = globalConfigPath.find_last_of("/\\");
    const std::string dir =
        (slashPos == std::string::npos) ? std::string() : globalConfigPath.substr(0, slashPos + 1);
    const std::string fileName =
        (slashPos == std::string::npos) ? globalConfigPath : globalConfigPath.substr(slashPos + 1);

    if (!explicitConfigArg)
    {
        return dir + "ModernConfig.ini";
    }

    const size_t dotPos = fileName.find_last_of('.');
    const std::string stem =
        (dotPos == std::string::npos || dotPos == 0) ? fileName : fileName.substr(0, dotPos);
    if (stem.empty())
    {
        return dir + "ModernConfig.ini";
    }
    return dir + stem + "_modern.ini";
}

bool ModernConfig_ParseIni(const std::string &text, ModernConfig &cfg)
{
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line))
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        const std::string trimmed = Trim(line);
        if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';' || trimmed[0] == '[')
        {
            continue;
        }
        const size_t eqPos = trimmed.find('=');
        if (eqPos == std::string::npos)
        {
            continue;
        }
        const std::string key = ToLower(Trim(trimmed.substr(0, eqPos)));
        std::string val = trimmed.substr(eqPos + 1);
        const size_t commentPos = val.find_first_of("#;");
        if (commentPos != std::string::npos)
        {
            val = val.substr(0, commentPos);
        }
        val = Trim(val);

        if (key == "modernhudenabled")
        {
            cfg.ModernHudEnabled = ParseBool(val, cfg.ModernHudEnabled);
        }
        else if (key == "visualpreset")
        {
            cfg.VisualPreset = ParseVisualPreset(val, cfg.VisualPreset);
        }
        else if (key == "dofenabled")
        {
            cfg.DoFEnabled = ParseBool(val, cfg.DoFEnabled);
        }
        else if (key == "dofintensity")
        {
            int parsed = cfg.DoFIntensity;
            if (ParseIntNoThrow(val, parsed))
            {
                cfg.DoFIntensity = parsed;
            }
        }
        else if (key == "upscalefilter")
        {
            cfg.UpscaleFilter = ParseUpscaleFilter(val, cfg.UpscaleFilter);
        }
        else if (key == "retinahidpi")
        {
            cfg.RetinaHiDpi = ParseBool(val, cfg.RetinaHiDpi);
        }
        else if (key == "smoothcamera")
        {
            cfg.SmoothCamera = ParseBool(val, cfg.SmoothCamera);
        }
        else if (key == "modernfct")
        {
            cfg.ModernFct = ParseBool(val, cfg.ModernFct);
        }
        else if (key == "microshake")
        {
            cfg.MicroShake = ParseBool(val, cfg.MicroShake);
        }
        else if (key == "spatialaudio")
        {
            cfg.SpatialAudio = ParseBool(val, cfg.SpatialAudio);
        }
        else if (key == "wasdenabled")
        {
            cfg.WasdEnabled = ParseBool(val, cfg.WasdEnabled);
        }
        else if (key == "contextualinteractenabled")
        {
            cfg.ContextualInteractEnabled = ParseBool(val, cfg.ContextualInteractEnabled);
        }
        else if (key == "renderertier")
        {
            cfg.RendererTier = ParseRendererTier(val, cfg.RendererTier);
        }
        else if (key == "upscalermode")
        {
            cfg.UpscalerMode = ParseUpscalerMode(val, cfg.UpscalerMode);
        }
    }

    ModernConfig_Sanitize(cfg);
    return true;
}

std::string ModernConfig_SerializeIni(const ModernConfig &cfg)
{
    ModernConfig clean = cfg;
    ModernConfig_Sanitize(clean);

    std::ostringstream out;
    out << "[Modern]\n";
    out << "ModernHudEnabled=" << (clean.ModernHudEnabled ? "true" : "false") << "\n";
    out << "VisualPreset=" << clean.VisualPreset << "\n";
    out << "DoFEnabled=" << (clean.DoFEnabled ? "true" : "false") << "\n";
    out << "DoFIntensity=" << clean.DoFIntensity << "\n";
    out << "UpscaleFilter=" << clean.UpscaleFilter << "\n";
    out << "RetinaHiDpi=" << (clean.RetinaHiDpi ? "true" : "false") << "\n";
    out << "SmoothCamera=" << (clean.SmoothCamera ? "true" : "false") << "\n";
    out << "ModernFct=" << (clean.ModernFct ? "true" : "false") << "\n";
    out << "MicroShake=" << (clean.MicroShake ? "true" : "false") << "\n";
    out << "SpatialAudio=" << (clean.SpatialAudio ? "true" : "false") << "\n";
    out << "WasdEnabled=" << (clean.WasdEnabled ? "true" : "false") << "\n";
    out << "ContextualInteractEnabled=" << (clean.ContextualInteractEnabled ? "true" : "false")
        << "\n";
    out << "RendererTier=" << clean.RendererTier << "\n";
    out << "UpscalerMode=" << clean.UpscalerMode << "\n";
    return out.str();
}

bool ModernConfig_LoadFromFile(const std::string &path, ModernConfig &cfg)
{
    ModernConfig_ResetDefaults(cfg);
    if (path.empty())
    {
        return false;
    }
    std::ifstream in(path.c_str(), std::ios::in | std::ios::binary);
    if (!in.is_open())
    {
        return false;
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    if (!in.good() && !in.eof())
    {
        return false;
    }
    return ModernConfig_ParseIni(buf.str(), cfg);
}

bool ModernConfig_SaveToFile(const std::string &path, const ModernConfig &cfg)
{
    if (path.empty())
    {
        return false;
    }
    std::ofstream out(path.c_str(), std::ios::out | std::ios::trunc | std::ios::binary);
    if (!out.is_open())
    {
        return false;
    }
    const std::string data = ModernConfig_SerializeIni(cfg);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    out.flush();
    return out.good();
}

void ModernConfig_SetActivePath(const std::string &path)
{
    s_ActivePath = path;
}

const std::string &ModernConfig_GetActivePath()
{
    return s_ActivePath;
}

bool ModernConfig_LoadActive()
{
    return ModernConfig_LoadFromFile(s_ActivePath, g_ModernConfig);
}

bool ModernConfig_SaveActive()
{
    return ModernConfig_SaveToFile(s_ActivePath, g_ModernConfig);
}

} // namespace xuoassist
