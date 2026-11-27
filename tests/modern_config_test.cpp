// SPDX-License-Identifier: AGPL-3.0-or-later

#include <cstdio>
#include <string>

#include "Assistant/core/modernconfig.h"

namespace {

int g_Failures = 0;

#define EXPECT_TRUE(cond)                                                                      \
    do                                                                                         \
    {                                                                                          \
        if (!(cond))                                                                           \
        {                                                                                      \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            ++g_Failures;                                                                      \
        }                                                                                      \
    } while (0)

void TestDefaults()
{
    xuoassist::ModernConfig cfg;
    EXPECT_TRUE(!cfg.ModernHudEnabled);
    EXPECT_TRUE(cfg.VisualPreset == 0);
    EXPECT_TRUE(!cfg.DoFEnabled);
    EXPECT_TRUE(cfg.DoFIntensity == 0);
    EXPECT_TRUE(cfg.UpscaleFilter == 0);
    EXPECT_TRUE(!cfg.RetinaHiDpi);
    EXPECT_TRUE(!cfg.SmoothCamera);
    EXPECT_TRUE(!cfg.ModernFct);
    EXPECT_TRUE(!cfg.MicroShake);
    EXPECT_TRUE(!cfg.SpatialAudio);
    EXPECT_TRUE(!cfg.WasdEnabled);
    EXPECT_TRUE(!cfg.ContextualInteractEnabled);
}

void TestPathDerivation()
{
    EXPECT_TRUE(
        xuoassist::ModernConfig_DerivePath("/tmp/app/crossuo.cfg", false) ==
        "/tmp/app/ModernConfig.ini");
    EXPECT_TRUE(
        xuoassist::ModernConfig_DerivePath("crossuo.cfg", false) == "ModernConfig.ini");
    EXPECT_TRUE(
        xuoassist::ModernConfig_DerivePath("/tmp/profiles/sandbox-l3.cfg", true) ==
        "/tmp/profiles/sandbox-l3_modern.ini");
    EXPECT_TRUE(
        xuoassist::ModernConfig_DerivePath("sandbox-l3.cfg", true) == "sandbox-l3_modern.ini");
    EXPECT_TRUE(
        xuoassist::ModernConfig_DerivePath("/tmp/profiles/custom_profile", true) ==
        "/tmp/profiles/custom_profile_modern.ini");
    EXPECT_TRUE(xuoassist::ModernConfig_DerivePath("", false) == "ModernConfig.ini");
}

void TestParseAllTwelveFieldsAndSanitize()
{
    const char *ini =
        "# Comment line\n"
        "[Modern]\n"
        "ModernHudEnabled = yes\n"
        "VisualPreset = HD2D_Diorama ; inline comment\n"
        "DoFEnabled = 1\n"
        "DoFIntensity = 65%\n"
        "UpscaleFilter = MMpx\n"
        "RetinaHiDpi = true\n"
        "SmoothCamera = on\n"
        "ModernFct = true\n"
        "MicroShake = yes\n"
        "SpatialAudio = 1\n"
        "WasdEnabled = true\n"
        "ContextualInteractEnabled = yes\n"
        "RendererTier = 2\n" // future MOD-039 field must be ignored cleanly
        "UpscalerMode = 3\n";

    xuoassist::ModernConfig cfg;
    EXPECT_TRUE(xuoassist::ModernConfig_ParseIni(ini, cfg));
    EXPECT_TRUE(cfg.ModernHudEnabled);
    EXPECT_TRUE(cfg.VisualPreset == 1);
    EXPECT_TRUE(cfg.DoFEnabled);
    EXPECT_TRUE(cfg.DoFIntensity == 65);
    EXPECT_TRUE(cfg.UpscaleFilter == 2);
    EXPECT_TRUE(cfg.RetinaHiDpi);
    EXPECT_TRUE(cfg.SmoothCamera);
    EXPECT_TRUE(cfg.ModernFct);
    EXPECT_TRUE(cfg.MicroShake);
    EXPECT_TRUE(cfg.SpatialAudio);
    EXPECT_TRUE(cfg.WasdEnabled);
    EXPECT_TRUE(cfg.ContextualInteractEnabled);

    // Out-of-range values clamp cleanly.
    const char *clampedIni =
        "VisualPreset = 99\n"
        "DoFIntensity = 250\n"
        "UpscaleFilter = -4\n";
    xuoassist::ModernConfig clamped;
    EXPECT_TRUE(xuoassist::ModernConfig_ParseIni(clampedIni, clamped));
    EXPECT_TRUE(clamped.VisualPreset == 2);
    EXPECT_TRUE(clamped.DoFIntensity == 100);
    EXPECT_TRUE(clamped.UpscaleFilter == 0);
}

void TestFileRoundtrip()
{
    const std::string tmpPath = "/tmp/xuo_modern_config_test_roundtrip.ini";
    std::remove(tmpPath.c_str());

    xuoassist::ModernConfig missing;
    missing.ModernHudEnabled = true;
    EXPECT_TRUE(!xuoassist::ModernConfig_LoadFromFile(tmpPath, missing));
    EXPECT_TRUE(!missing.ModernHudEnabled); // reset to defaults on missing file

    xuoassist::ModernConfig saved;
    saved.ModernHudEnabled = true;
    saved.VisualPreset = 2;
    saved.DoFEnabled = true;
    saved.DoFIntensity = 42;
    saved.UpscaleFilter = 1;
    saved.RetinaHiDpi = true;
    saved.SmoothCamera = true;
    saved.ModernFct = true;
    saved.MicroShake = true;
    saved.SpatialAudio = true;
    saved.WasdEnabled = true;
    saved.ContextualInteractEnabled = true;

    EXPECT_TRUE(xuoassist::ModernConfig_SaveToFile(tmpPath, saved));

    xuoassist::ModernConfig loaded;
    EXPECT_TRUE(xuoassist::ModernConfig_LoadFromFile(tmpPath, loaded));
    EXPECT_TRUE(loaded.ModernHudEnabled == saved.ModernHudEnabled);
    EXPECT_TRUE(loaded.VisualPreset == saved.VisualPreset);
    EXPECT_TRUE(loaded.DoFEnabled == saved.DoFEnabled);
    EXPECT_TRUE(loaded.DoFIntensity == saved.DoFIntensity);
    EXPECT_TRUE(loaded.UpscaleFilter == saved.UpscaleFilter);
    EXPECT_TRUE(loaded.RetinaHiDpi == saved.RetinaHiDpi);
    EXPECT_TRUE(loaded.SmoothCamera == saved.SmoothCamera);
    EXPECT_TRUE(loaded.ModernFct == saved.ModernFct);
    EXPECT_TRUE(loaded.MicroShake == saved.MicroShake);
    EXPECT_TRUE(loaded.SpatialAudio == saved.SpatialAudio);
    EXPECT_TRUE(loaded.WasdEnabled == saved.WasdEnabled);
    EXPECT_TRUE(loaded.ContextualInteractEnabled == saved.ContextualInteractEnabled);

    // Active path helper roundtrip.
    xuoassist::ModernConfig_SetActivePath(tmpPath);
    EXPECT_TRUE(xuoassist::ModernConfig_GetActivePath() == tmpPath);
    xuoassist::ModernConfig_ResetDefaults(xuoassist::g_ModernConfig);
    EXPECT_TRUE(xuoassist::ModernConfig_LoadActive());
    EXPECT_TRUE(xuoassist::g_ModernConfig.ModernHudEnabled);
    EXPECT_TRUE(xuoassist::g_ModernConfig.DoFIntensity == 42);
    EXPECT_TRUE(xuoassist::g_ModernConfig.ContextualInteractEnabled);

    std::remove(tmpPath.c_str());
}

} // namespace

int main()
{
    TestDefaults();
    TestPathDerivation();
    TestParseAllTwelveFieldsAndSanitize();
    TestFileRoundtrip();
    if (g_Failures != 0)
    {
        std::fprintf(stderr, "modern_config_test: %d failure(s)\n", g_Failures);
        return 1;
    }
    std::printf("modern_config_test: all tests passed\n");
    return 0;
}
