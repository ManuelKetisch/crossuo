// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CrossUO Team

#include "ArtReplacer.h"

#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#include <common/logging/logging.h>
#include <external/basisu/basisu_transcoder.h>
#include <external/gfx/stb_image.h>
#include <xuocore/common.h>       // LOG_* compat macros
#include <xuocore/uodata_color.h> // uo_color32_to_16
#include "Renderer/RenderAPI.h"
#if defined(XUO_SDL_GPU)
#include "Renderer/GPU/RenderGPUDevice.h"
#endif

#define LOGGER_MODULE Client

#ifndef GL_COMPRESSED_RGBA_ASTC_4x4_KHR
#define GL_COMPRESSED_RGBA_ASTC_4x4_KHR 0x93B0
#endif
#ifndef GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR
#define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR 0x93D0
#endif

namespace
{

fs_path s_root;
fs_path s_install_dir;
bool s_initialized = false;
std::mutex s_mutex; // double-buffered draw threads share the manifest lookup table

ArtPackManifest s_manifest;
ArtReplacerEvictCallback s_evictCb = nullptr;
void *s_evictUserData = nullptr;

struct TargetFormatChoice
{
    bool compressed = false;
    basisu::TranscoderTargetFormat albedoFmt = basisu::TargetFormat_RGBA8;
    basisu::TranscoderTargetFormat normalFmt = basisu::TargetFormat_RGBA8;
    basisu::TranscoderTargetFormat emissiveFmt = basisu::TargetFormat_RGBA8;
    uint32_t glFormatAlbedo = 0u;
    uint32_t glFormatNormal = 0u;
    uint32_t glFormatEmissive = 0u;
};

TargetFormatChoice SelectBackendTargetFormats(bool wantCompressed, bool albedoIsSrgb)
{
    TargetFormatChoice choice;
    if (!wantCompressed)
    {
        choice.compressed = false;
        return choice;
    }

#if defined(USE_GL3) || defined(USE_GLES)
    if (Render_HDArrayGetBudgetMode() == HDArrayBudgetMode_TierA_RGBA8Fallback)
    {
        choice.compressed = false;
        return choice;
    }
#endif

#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend() && RenderGPUDevice_SupportsASTC4x4())
    {
        // Standardize albedo tier format to ASTC_4x4_UNORM so mixing sRGB/linear KTX2
        // flags never splits a single tiered HD bucket into standalone 2D fallbacks.
        (void)albedoIsSrgb;
        choice.compressed = true;
        choice.albedoFmt = basisu::TargetFormat_ASTC_4x4_RGBA;
        choice.normalFmt = basisu::TargetFormat_ASTC_4x4_RGBA;
        choice.emissiveFmt = basisu::TargetFormat_ASTC_4x4_RGBA;
        choice.glFormatAlbedo = uint32_t(GL_COMPRESSED_RGBA_ASTC_4x4_KHR);
        choice.glFormatNormal = uint32_t(GL_COMPRESSED_RGBA_ASTC_4x4_KHR);
        choice.glFormatEmissive = uint32_t(GL_COMPRESSED_RGBA_ASTC_4x4_KHR);
        return choice;
    }
#endif

    // macOS OpenGL 4.1 Core (and non-ASTC GPU backends):
    // BC3/DXT5 for albedo & _e, and DXT5nm (X->Alpha, Y->Green) for _n (ADR-003 §3.1).
    (void)albedoIsSrgb;
    choice.compressed = true;
    choice.albedoFmt = basisu::TargetFormat_BC3_RGBA;
    choice.normalFmt = basisu::TargetFormat_BC3_DXT5nm;
    choice.emissiveFmt = basisu::TargetFormat_BC3_RGBA;
    choice.glFormatAlbedo = uint32_t(GL_COMPRESSED_RGBA_S3TC_DXT5_EXT);
    choice.glFormatNormal = uint32_t(GL_COMPRESSED_RGBA_S3TC_DXT5_EXT);
    choice.glFormatEmissive = uint32_t(GL_COMPRESSED_RGBA_S3TC_DXT5_EXT);
    return choice;
}

fs_path FindImagesRoot(const fs_path &install_dir)
{
    static const char *const names[] = { "ExternalImages", "externalimages" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
    {
        const fs_path path = fs_path_join(install_dir, names[i]);
        if (fs_path_exists(path))
        {
            return path;
        }
    }
    if (fs_path_empty(install_dir))
    {
        return fs_path();
    }
    const fs_path insensitive = fs_insensitive(fs_path_join(install_dir, "ExternalImages"));
    return fs_path_exists(insensitive) ? insensitive : fs_path();
}

void ForwardEvictChanges(
    const std::vector<ArtPackChange> &changes, ArtReplacerEvictCallback cb, void *userData)
{
    if (cb == nullptr)
    {
        return;
    }
    for (size_t i = 0; i < changes.size(); ++i)
    {
        const ArtPackChange &ch = changes[i];
        cb(int(ch.kind), ch.id, ch.isAnimFrame, ch.animGraphic, userData);
    }
}

bool ReadBinaryFile(const std::string &path, std::vector<uint8_t> &outBytes)
{
    std::ifstream ifs(path.c_str(), std::ios::in | std::ios::binary | std::ios::ate);
    if (!ifs.is_open())
    {
        return false;
    }
    const std::streamoff sz = ifs.tellg();
    if (sz <= 0 || sz > 128LL * 1024LL * 1024LL)
    {
        return false;
    }
    outBytes.resize(size_t(sz));
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char *>(outBytes.data()), sz))
    {
        outBytes.clear();
        return false;
    }
    return true;
}

// Decodes PNG/BMP/JPG or KTX2 into top-down RGBA8 (0xAABBGGRR words, R in low byte).
bool DecodePathToRgba32(
    const std::string &path, std::vector<uint32_t> &outPixels, int &outW, int &outH)
{
    outPixels.clear();
    outW = 0;
    outH = 0;
    if (path.empty())
    {
        return false;
    }

    std::vector<uint8_t> fileBytes;
    if (!ReadBinaryFile(path, fileBytes))
    {
        return false;
    }

    if (basisu::IsKtx2Data(fileBytes.data(), fileBytes.size()))
    {
        basisu::Ktx2HeaderInfo hdr;
        std::vector<basisu::TranscodedMipLevel> levels;
        const basisu::TranscodeStatus st = basisu::TranscodeKtx2AllLevels(
            fileBytes.data(), fileBytes.size(), basisu::TargetFormat_RGBA8, hdr, levels, 1u);
        if (st != basisu::TranscodeStatus_Ok || levels.empty() ||
            levels[0].width == 0u || levels[0].height == 0u ||
            levels[0].width > 0x4000u || levels[0].height > 0x4000u)
        {
            LOG_ERROR("art replacer: KTX2 RGBA8 decode failed for \"%s\" (status=%u)",
                      path.c_str(),
                      unsigned(st));
            return false;
        }
        outW = int(levels[0].width);
        outH = int(levels[0].height);
        const size_t pixelCount = size_t(outW) * size_t(outH);
        outPixels.resize(pixelCount);
        const uint8_t *src = levels[0].data.data();
        for (size_t i = 0; i < pixelCount; ++i)
        {
            const uint8_t *px = src + i * 4u;
            outPixels[i] = uint32_t(px[0]) | (uint32_t(px[1]) << 8u) |
                           (uint32_t(px[2]) << 16u) | (uint32_t(px[3]) << 24u);
        }
        return true;
    }

    int w = 0;
    int h = 0;
    int comp = 0;
    uint8_t *rgba = stbi_load_from_memory(
        fileBytes.data(), int(fileBytes.size()), &w, &h, &comp, 4);
    if (rgba == nullptr)
    {
        LOG_ERROR("art replacer: could not decode \"%s\": %s", path.c_str(), stbi_failure_reason());
        return false;
    }
    if (w <= 0 || h <= 0 || w > 0x4000 || h > 0x4000)
    {
        LOG_ERROR("art replacer: \"%s\" has an unusable size (%dx%d)", path.c_str(), w, h);
        stbi_image_free(rgba);
        return false;
    }
    const size_t pixelCount = size_t(w) * size_t(h);
    outPixels.resize(pixelCount);
    for (size_t i = 0; i < pixelCount; ++i)
    {
        const uint8_t *px = rgba + i * 4u;
        outPixels[i] = uint32_t(px[0]) | (uint32_t(px[1]) << 8u) |
                       (uint32_t(px[2]) << 16u) | (uint32_t(px[3]) << 24u);
    }
    stbi_image_free(rgba);
    outW = w;
    outH = h;
    return true;
}

bool DecodePathTo16(
    const std::string &path, std::vector<uint16_t> &pixels, short &width, short &height)
{
    std::vector<uint32_t> rgba32;
    int w = 0;
    int h = 0;
    if (!DecodePathToRgba32(path, rgba32, w, h))
    {
        return false;
    }
    pixels.resize(rgba32.size());
    for (size_t i = 0; i < rgba32.size(); ++i)
    {
        const uint32_t c = rgba32[i];
        const uint8_t r = uint8_t(c & 0xFFu);
        const uint8_t g = uint8_t((c >> 8u) & 0xFFu);
        const uint8_t b = uint8_t((c >> 16u) & 0xFFu);
        const uint8_t a = uint8_t((c >> 24u) & 0xFFu);
        pixels[i] =
            a < 128u ? uint16_t(0)
                     : uint16_t(0x8000u | uo_color32_to_16((uint32_t(r) << 16u) |
                                                           (uint32_t(g) << 8u) | uint32_t(b)));
    }
    width = short(w);
    height = short(h);
    return true;
}

bool DecodeChannelMips(
    const std::string &path,
    basisu::TranscoderTargetFormat targetFmt,
    uint32_t expectedW,
    uint32_t expectedH,
    uint32_t maxMipLevels,
    std::vector<ArtReplacerHDMip> &outMips,
    uint32_t &outW,
    uint32_t &outH,
    bool &outIsSrgb,
    std::vector<uint32_t> *outRgbaHitMap)
{
    outMips.clear();
    outW = 0u;
    outH = 0u;
    outIsSrgb = false;
    if (path.empty())
    {
        return false;
    }

    std::vector<uint8_t> fileBytes;
    if (!ReadBinaryFile(path, fileBytes))
    {
        return false;
    }

    if (basisu::IsKtx2Data(fileBytes.data(), fileBytes.size()))
    {
        basisu::Ktx2HeaderInfo hdr;
        std::vector<basisu::TranscodedMipLevel> levels;
        const basisu::TranscodeStatus st = basisu::TranscodeKtx2AllLevels(
            fileBytes.data(), fileBytes.size(), targetFmt, hdr, levels, maxMipLevels);
        if (st != basisu::TranscodeStatus_Ok || levels.empty())
        {
            LOG_ERROR("art replacer: KTX2 transcode failed for \"%s\" (status=%u)",
                      path.c_str(),
                      unsigned(st));
            return false;
        }
        if ((expectedW > 0u && hdr.pixelWidth != expectedW) ||
            (expectedH > 0u && hdr.pixelHeight != expectedH))
        {
            LOG_ERROR(
                "art replacer: sidecar \"%s\" dimensions (%ux%u) do not match albedo (%ux%u)",
                path.c_str(),
                unsigned(hdr.pixelWidth),
                unsigned(hdr.pixelHeight),
                unsigned(expectedW),
                unsigned(expectedH));
            return false;
        }
        outW = hdr.pixelWidth;
        outH = hdr.pixelHeight;
        outIsSrgb = hdr.isSrgb;
        outMips.resize(levels.size());
        for (size_t i = 0; i < levels.size(); ++i)
        {
            outMips[i].width = levels[i].width;
            outMips[i].height = levels[i].height;
            outMips[i].paddedWidth = levels[i].paddedWidth;
            outMips[i].paddedHeight = levels[i].paddedHeight;
            outMips[i].bytes.swap(levels[i].data);
        }

        if (outRgbaHitMap != nullptr)
        {
            if (targetFmt == basisu::TargetFormat_RGBA8 && !outMips.empty())
            {
                const size_t pxCount = size_t(outW) * size_t(outH);
                outRgbaHitMap->resize(pxCount);
                const uint8_t *src = outMips[0].bytes.data();
                for (size_t i = 0; i < pxCount; ++i)
                {
                    const uint8_t *px = src + i * 4u;
                    (*outRgbaHitMap)[i] = uint32_t(px[0]) | (uint32_t(px[1]) << 8u) |
                                          (uint32_t(px[2]) << 16u) | (uint32_t(px[3]) << 24u);
                }
            }
            else
            {
                basisu::TranscodedMipLevel rgbaMip;
                if (basisu::TranscodeKtx2Level(
                        fileBytes.data(),
                        fileBytes.size(),
                        hdr,
                        0u,
                        basisu::TargetFormat_RGBA8,
                        rgbaMip) == basisu::TranscodeStatus_Ok)
                {
                    const size_t pxCount = size_t(rgbaMip.width) * size_t(rgbaMip.height);
                    outRgbaHitMap->resize(pxCount);
                    const uint8_t *src = rgbaMip.data.data();
                    for (size_t i = 0; i < pxCount; ++i)
                    {
                        const uint8_t *px = src + i * 4u;
                        (*outRgbaHitMap)[i] = uint32_t(px[0]) | (uint32_t(px[1]) << 8u) |
                                              (uint32_t(px[2]) << 16u) | (uint32_t(px[3]) << 24u);
                    }
                }
            }
        }
        return true;
    }

    // PNG / BMP / JPG fallback input
    int w = 0;
    int h = 0;
    int comp = 0;
    uint8_t *rgba = stbi_load_from_memory(
        fileBytes.data(), int(fileBytes.size()), &w, &h, &comp, 4);
    if (rgba == nullptr)
    {
        LOG_ERROR("art replacer: could not decode \"%s\": %s", path.c_str(), stbi_failure_reason());
        return false;
    }
    if (w <= 0 || h <= 0 || w > 0x4000 || h > 0x4000)
    {
        stbi_image_free(rgba);
        return false;
    }
    if ((expectedW > 0u && uint32_t(w) != expectedW) ||
        (expectedH > 0u && uint32_t(h) != expectedH))
    {
        stbi_image_free(rgba);
        return false;
    }

    basisu::TranscodedMipLevel encoded;
    const bool encOk = basisu::EncodeRGBA8ToTarget(rgba, uint32_t(w), uint32_t(h), targetFmt, encoded);
    if (encOk && outRgbaHitMap != nullptr)
    {
        const size_t pxCount = size_t(w) * size_t(h);
        outRgbaHitMap->resize(pxCount);
        for (size_t i = 0; i < pxCount; ++i)
        {
            const uint8_t *px = rgba + i * 4u;
            (*outRgbaHitMap)[i] = uint32_t(px[0]) | (uint32_t(px[1]) << 8u) |
                                  (uint32_t(px[2]) << 16u) | (uint32_t(px[3]) << 24u);
        }
    }
    stbi_image_free(rgba);
    if (!encOk)
    {
        return false;
    }

    outW = uint32_t(w);
    outH = uint32_t(h);
    outMips.resize(1u);
    outMips[0].width = encoded.width;
    outMips[0].height = encoded.height;
    outMips[0].paddedWidth = encoded.paddedWidth;
    outMips[0].paddedHeight = encoded.paddedHeight;
    outMips[0].bytes.swap(encoded.data);
    return true;
}

bool DecodeEntryToHDAsset(
    const ArtPackEntry &entry,
    int expectedLogicalW,
    int expectedLogicalH,
    bool needHitMapRgba,
    ArtReplacerHDAsset &outAsset)
{
    outAsset = ArtReplacerHDAsset{};
    if (entry.albedoPath.empty())
    {
        return false;
    }

    // Compressed KTX2 path uses BC3/DXT5nm (GL 4.1) or ASTC 4x4 (Metal/SDL_GPU);
    // PNG fallback stays uncompressed RGBA8 unless all assets are KTX2.
    const bool wantCompressed = entry.albedoIsKtx2;
    TargetFormatChoice fmt = SelectBackendTargetFormats(wantCompressed, false);

    uint32_t physW = 0u;
    uint32_t physH = 0u;
    bool albedoSrgb = false;
    if (!DecodeChannelMips(
            entry.albedoPath,
            fmt.albedoFmt,
            0u,
            0u,
            0u,
            outAsset.albedoMips,
            physW,
            physH,
            albedoSrgb,
            needHitMapRgba ? &outAsset.albedoRgbaForHitMap : nullptr))
    {
        return false;
    }

    // Re-evaluate sRGB ASTC internal format if KTX2 DFD marked sRGB
    if (albedoSrgb && fmt.compressed)
    {
        fmt = SelectBackendTargetFormats(true, true);
    }

    const uint32_t maxSidecarMips = uint32_t(outAsset.albedoMips.size());
    if (!entry.normalPath.empty())
    {
        uint32_t nw = 0u;
        uint32_t nh = 0u;
        bool nSrgb = false;
        if (DecodeChannelMips(
                entry.normalPath,
                fmt.normalFmt,
                physW,
                physH,
                maxSidecarMips,
                outAsset.normalMips,
                nw,
                nh,
                nSrgb,
                nullptr))
        {
            outAsset.hasNormal = !outAsset.normalMips.empty();
        }
    }

    if (!entry.emissivePath.empty())
    {
        uint32_t ew = 0u;
        uint32_t eh = 0u;
        bool eSrgb = false;
        if (DecodeChannelMips(
                entry.emissivePath,
                fmt.emissiveFmt,
                physW,
                physH,
                maxSidecarMips,
                outAsset.emissiveMips,
                ew,
                eh,
                eSrgb,
                nullptr))
        {
            outAsset.hasEmissive = !outAsset.emissiveMips.empty();
        }
    }

    // Keep mip count aligned across all present channels so compressed upload validation passes.
    size_t commonMips = outAsset.albedoMips.size();
    if (outAsset.hasNormal && outAsset.normalMips.size() < commonMips)
    {
        commonMips = outAsset.normalMips.size();
    }
    if (outAsset.hasEmissive && outAsset.emissiveMips.size() < commonMips)
    {
        commonMips = outAsset.emissiveMips.size();
    }
    if (commonMips == 0u)
    {
        return false;
    }
    outAsset.albedoMips.resize(commonMips);
    if (outAsset.hasNormal)
    {
        outAsset.normalMips.resize(commonMips);
    }
    if (outAsset.hasEmissive)
    {
        outAsset.emissiveMips.resize(commonMips);
    }

    // Resolve integer TexScale (1, 2, or 4) and locked logical 1x UO dimensions (ADR-003 §3.3).
    uint8_t resolvedScale = ArtPackManifest::ValidateTexScale(int(entry.texScale), 1u);
    if (expectedLogicalW > 0 && expectedLogicalH > 0)
    {
        if (resolvedScale == 1u &&
            (int(physW) > expectedLogicalW || int(physH) > expectedLogicalH))
        {
            resolvedScale = ArtPackManifest::InferTexScaleFromDims(
                int(physW), int(physH), expectedLogicalW, expectedLogicalH);
        }
        outAsset.logicalWidth = expectedLogicalW;
        outAsset.logicalHeight = expectedLogicalH;
    }
    else
    {
        outAsset.logicalWidth = std::max(1, int((physW + resolvedScale / 2u) / resolvedScale));
        outAsset.logicalHeight = std::max(1, int((physH + resolvedScale / 2u) / resolvedScale));
    }

    outAsset.physicalWidth = int(physW);
    outAsset.physicalHeight = int(physH);
    outAsset.texScale = float(resolvedScale);
    outAsset.compressed = fmt.compressed;
    outAsset.internalFormatAlbedo = fmt.glFormatAlbedo;
    outAsset.internalFormatNormal = fmt.glFormatNormal;
    outAsset.internalFormatEmissive = fmt.glFormatEmissive;
    return true;
}

} // namespace

void art_replacer_init(const fs_path &install_dir)
{
    if (fs_path_empty(install_dir))
    {
        return;
    }
    basisu::TranscoderInit();
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_initialized)
        {
            return;
        }
        s_initialized = true;
        s_install_dir = install_dir;
        s_root = FindImagesRoot(s_install_dir);
        if (!fs_path_empty(s_root))
        {
            LOG_INFO("art replacer: images root %s", fs_path_ascii(s_root));
            s_manifest.Rebuild(fs_path_str(s_root));
            const ArtPackManifestStats stats = s_manifest.Stats();
            LOG_INFO(
                "art replacer: indexed %llu entries (+%llu anim frames) in %llu stat calls",
                (unsigned long long)stats.entryCount,
                (unsigned long long)stats.animFrameCount,
                (unsigned long long)stats.statCallsDuringBuild);
        }
    }
}

void art_replacer_update_root()
{
    std::vector<ArtPackChange> changes;
    ArtReplacerEvictCallback cb = nullptr;
    void *userData = nullptr;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_initialized || !fs_path_empty(s_root) || fs_path_empty(s_install_dir))
        {
            return;
        }
        s_root = FindImagesRoot(s_install_dir);
        if (fs_path_empty(s_root))
        {
            return;
        }
        LOG_INFO("art replacer: images root discovered %s", fs_path_ascii(s_root));
        const ArtPackRebuildResult res = s_manifest.Rebuild(fs_path_str(s_root));
        changes = res.changes;
        cb = s_evictCb;
        userData = s_evictUserData;
    }
    ForwardEvictChanges(changes, cb, userData);
}

void art_replacer_rebuild_manifest()
{
    std::vector<ArtPackChange> changes;
    ArtReplacerEvictCallback cb = nullptr;
    void *userData = nullptr;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_initialized)
        {
            return;
        }
        if (fs_path_empty(s_root) && !fs_path_empty(s_install_dir))
        {
            s_root = FindImagesRoot(s_install_dir);
        }
        const std::string rootStr = fs_path_empty(s_root) ? std::string() : fs_path_str(s_root);
        const ArtPackRebuildResult res = s_manifest.Rebuild(rootStr);
        changes = res.changes;
        cb = s_evictCb;
        userData = s_evictUserData;
        if (!rootStr.empty())
        {
            const ArtPackManifestStats stats = s_manifest.Stats();
            LOG_INFO(
                "art replacer: manifest gen=%llu entries=%llu animFrames=%llu changes=%zu",
                (unsigned long long)stats.generation,
                (unsigned long long)stats.entryCount,
                (unsigned long long)stats.animFrameCount,
                changes.size());
        }
    }
    ForwardEvictChanges(changes, cb, userData);
}

bool art_replacer_check_mtime()
{
    std::vector<ArtPackChange> changes;
    ArtReplacerEvictCallback cb = nullptr;
    void *userData = nullptr;
    bool rebuilt = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_initialized)
        {
            return false;
        }
        if (fs_path_empty(s_root))
        {
            if (fs_path_empty(s_install_dir))
            {
                return false;
            }
            s_root = FindImagesRoot(s_install_dir);
            if (fs_path_empty(s_root))
            {
                return false;
            }
            const ArtPackRebuildResult res = s_manifest.Rebuild(fs_path_str(s_root));
            changes = res.changes;
            rebuilt = true;
        }
        else
        {
            ArtPackRebuildResult res;
            rebuilt = s_manifest.CheckMtimeAndRebuild(nullptr, nullptr, &res);
            if (rebuilt)
            {
                changes = res.changes;
            }
        }
        cb = s_evictCb;
        userData = s_evictUserData;
    }
    if (rebuilt)
    {
        ForwardEvictChanges(changes, cb, userData);
    }
    return rebuilt;
}

uint64_t art_replacer_manifest_generation()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_manifest.Generation();
}

void art_replacer_set_evict_callback(ArtReplacerEvictCallback cb, void *userData)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_evictCb = cb;
    s_evictUserData = userData;
}

bool art_replacer_decode(
    const fs_path &path, std::vector<uint16_t> &pixels, short &width, short &height)
{
    return DecodePathTo16(fs_path_str(path), pixels, width, height);
}

bool art_replacer_decode_memory(
    const uint8_t *data, size_t size, std::vector<uint16_t> &pixels, short &width, short &height)
{
    if (data == nullptr || size == 0u)
    {
        return false;
    }
    if (basisu::IsKtx2Data(data, size))
    {
        basisu::Ktx2HeaderInfo hdr;
        std::vector<basisu::TranscodedMipLevel> levels;
        if (basisu::TranscodeKtx2AllLevels(
                data, size, basisu::TargetFormat_RGBA8, hdr, levels, 1u) !=
                basisu::TranscodeStatus_Ok ||
            levels.empty() || levels[0].width == 0u || levels[0].height == 0u ||
            levels[0].width > 0x4000u || levels[0].height > 0x4000u)
        {
            return false;
        }
        const size_t pxCount = size_t(levels[0].width) * size_t(levels[0].height);
        pixels.resize(pxCount);
        const uint8_t *src = levels[0].data.data();
        for (size_t i = 0; i < pxCount; ++i)
        {
            const uint8_t *px = src + i * 4u;
            pixels[i] =
                px[3] < 128u ? uint16_t(0)
                             : uint16_t(0x8000u | uo_color32_to_16((uint32_t(px[0]) << 16u) |
                                                                   (uint32_t(px[1]) << 8u) |
                                                                   uint32_t(px[2])));
        }
        width = short(levels[0].width);
        height = short(levels[0].height);
        return true;
    }

    int w = 0;
    int h = 0;
    int comp = 0;
    uint8_t *rgba = stbi_load_from_memory(data, int(size), &w, &h, &comp, 4);
    if (rgba == nullptr)
    {
        LOG_ERROR("art replacer: could not decode an in-memory image: %s", stbi_failure_reason());
        return false;
    }
    if (w <= 0 || h <= 0 || w > 0x4000 || h > 0x4000)
    {
        stbi_image_free(rgba);
        return false;
    }
    pixels.resize(size_t(w) * size_t(h));
    for (int i = 0; i < w * h; ++i)
    {
        const uint8_t *px = rgba + size_t(i) * 4u;
        pixels[size_t(i)] =
            px[3] < 128u ? uint16_t(0)
                         : uint16_t(0x8000u | uo_color32_to_16((uint32_t(px[0]) << 16u) |
                                                               (uint32_t(px[1]) << 8u) |
                                                               uint32_t(px[2])));
    }
    stbi_image_free(rgba);
    width = short(w);
    height = short(h);
    return true;
}

bool art_replacer_decode_image32(
    const fs_path &path, std::vector<uint32_t> &pixels, int &width, int &height)
{
    return DecodePathToRgba32(fs_path_str(path), pixels, width, height);
}

bool art_replacer_has(int kind, uint16_t id)
{
    // Strictly O(1) in-memory manifest check: ZERO stat() syscalls on cache miss!
    if (kind < 0 || kind >= ART_REPLACER_COUNT)
    {
        return false;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_initialized)
    {
        return false;
    }
    return s_manifest.Has(ArtAssetKind(kind), id);
}

bool art_replacer_has_any_kind(int kind)
{
    if (kind < 0 || kind >= ART_REPLACER_COUNT)
    {
        return false;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_initialized)
    {
        return false;
    }
    return s_manifest.HasAnyOfKind(ArtAssetKind(kind));
}

bool art_replacer_is_hd_asset(int kind, uint16_t id)
{
    if (kind < 0 || kind >= ART_REPLACER_COUNT)
    {
        return false;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_initialized)
    {
        return false;
    }
    const ArtPackEntry *entry = s_manifest.Find(ArtAssetKind(kind), id);
    return entry != nullptr && entry->IsHD();
}

bool art_replacer_pixels(
    int kind, uint16_t id, std::vector<uint16_t> &pixels, short &width, short &height)
{
    if (kind < 0 || kind >= ART_REPLACER_COUNT)
    {
        return false;
    }
    std::string albedoPath;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_initialized)
        {
            return false;
        }
        const ArtPackEntry *entry = s_manifest.Find(ArtAssetKind(kind), id);
        if (entry == nullptr || entry->albedoPath.empty())
        {
            return false;
        }
        albedoPath = entry->albedoPath;
    }
    return DecodePathTo16(albedoPath, pixels, width, height);
}

bool art_replacer_has_anim_frame(
    uint16_t graphic, uint8_t group, uint8_t direction, uint8_t frame)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_initialized || !s_manifest.HasAnyOfKind(ArtAssetKind_Anim))
    {
        return false;
    }
    return s_manifest.FindAnimFrame(graphic, group, direction, frame) != nullptr;
}

bool art_replacer_is_anim_hd_asset(
    uint16_t graphic, uint8_t group, uint8_t direction, uint8_t frame)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_initialized || !s_manifest.HasAnyOfKind(ArtAssetKind_Anim))
    {
        return false;
    }
    const ArtPackEntry *entry = s_manifest.FindAnimFrame(graphic, group, direction, frame);
    return entry != nullptr && entry->IsHD();
}

bool art_replacer_anim_pixels(
    uint16_t graphic,
    uint8_t group,
    uint8_t direction,
    uint8_t frame,
    std::vector<uint16_t> &pixels,
    short &width,
    short &height)
{
    std::string albedoPath;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_initialized || !s_manifest.HasAnyOfKind(ArtAssetKind_Anim))
        {
            return false;
        }
        const ArtPackEntry *entry = s_manifest.FindAnimFrame(graphic, group, direction, frame);
        if (entry == nullptr || entry->albedoPath.empty())
        {
            return false;
        }
        albedoPath = entry->albedoPath;
    }
    return DecodePathTo16(albedoPath, pixels, width, height);
}

bool art_replacer_decode_hd_asset(
    int kind,
    uint16_t id,
    int expectedLogicalW,
    int expectedLogicalH,
    bool needHitMapRgba,
    ArtReplacerHDAsset &outAsset)
{
    if (kind < 0 || kind >= ART_REPLACER_COUNT)
    {
        return false;
    }
    ArtPackEntry entryCopy;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_initialized)
        {
            return false;
        }
        const ArtPackEntry *entry = s_manifest.Find(ArtAssetKind(kind), id);
        if (entry == nullptr)
        {
            return false;
        }
        entryCopy = *entry;
    }
    return DecodeEntryToHDAsset(
        entryCopy, expectedLogicalW, expectedLogicalH, needHitMapRgba, outAsset);
}

bool art_replacer_decode_anim_hd_asset(
    uint16_t graphic,
    uint8_t group,
    uint8_t direction,
    uint8_t frame,
    int expectedLogicalW,
    int expectedLogicalH,
    bool needHitMapRgba,
    ArtReplacerHDAsset &outAsset)
{
    ArtPackEntry entryCopy;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_initialized || !s_manifest.HasAnyOfKind(ArtAssetKind_Anim))
        {
            return false;
        }
        const ArtPackEntry *entry = s_manifest.FindAnimFrame(graphic, group, direction, frame);
        if (entry == nullptr)
        {
            return false;
        }
        entryCopy = *entry;
    }
    return DecodeEntryToHDAsset(
        entryCopy, expectedLogicalW, expectedLogicalH, needHitMapRgba, outAsset);
}
