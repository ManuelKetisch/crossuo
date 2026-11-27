// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 CrossUO Team

// Self-contained C++14 KTX2 + BasisU/UASTC universal texture transcoder
// (ADR-003 §2, §3.1, §3.6 #4). Compiles strictly under
// -std=c++14 -fno-rtti -fno-exceptions -Wall -Wextra -Wshadow -Werror
// with zero external runtime dependencies.
//
// Supported KTX2 source payloads:
//   - BasisU UASTC 4x4 (KHR_DF_MODEL_UASTC = 166, vkFormat = 0)
//   - BasisLZ / ETC1S header detection (KHR_DF_MODEL_ETC1S = 163)
//   - Uncompressed RGBA8 (VK_FORMAT_R8G8B8A8_UNORM / SRGB)
//   - Pre-compressed BC3/DXT5 (VK_FORMAT_BC3_UNORM_BLOCK / SRGB_BLOCK)
//   - Pre-compressed ASTC 4x4 (VK_FORMAT_ASTC_4x4_UNORM_BLOCK / SRGB_BLOCK)
// Supported KTX2 supercompression schemes:
//   - None (0)
//   - Zstandard raw/RLE frame decoding (2) + explicit detection for FSE/compressed frames
//
// Supported runtime transcode targets:
//   - ASTC 4x4 RGBA (Metal / ADR-001b, 16 B per 4x4 block)
//   - BC3 / DXT5 RGBA (macOS GL 4.1 Core albedo & _e, 16 B per 4x4 block)
//   - BC3 / DXT5nm (macOS GL 4.1 Core _n normals: X -> Alpha, Y -> Green, 16 B per 4x4 block)
//   - RGBA8 (uncompressed fallback & hit-mask alpha extraction, 4 B per pixel)

#pragma once

#include <stddef.h>
#include <stdint.h>

#include <vector>

namespace basisu
{

static constexpr uint32_t KTX2_HEADER_SIZE = 80u;
static constexpr uint32_t KTX2_LEVEL_INDEX_ENTRY_SIZE = 24u;

enum Ktx2SupercompressionScheme : uint32_t
{
    KTX2_SS_NONE = 0u,
    KTX2_SS_BASISLZ = 1u,
    KTX2_SS_ZSTANDARD = 2u,
    KTX2_SS_ZLIB = 3u,
};

enum Ktx2VkFormat : uint32_t
{
    VK_FORMAT_UNDEFINED = 0u,
    VK_FORMAT_R8G8B8A8_UNORM = 37u,
    VK_FORMAT_R8G8B8A8_SRGB = 43u,
    VK_FORMAT_BC3_UNORM_BLOCK = 137u,
    VK_FORMAT_BC3_SRGB_BLOCK = 138u,
    VK_FORMAT_ASTC_4x4_UNORM_BLOCK = 157u,
    VK_FORMAT_ASTC_4x4_SRGB_BLOCK = 158u,
};

enum Ktx2DfdColorModel : uint8_t
{
    KHR_DF_MODEL_UNSPECIFIED = 0u,
    KHR_DF_MODEL_RGBSDA = 1u,
    KHR_DF_MODEL_BC3 = 130u,
    KHR_DF_MODEL_ASTC = 162u,
    KHR_DF_MODEL_ETC1S = 163u,
    KHR_DF_MODEL_UASTC = 166u,
};

enum Ktx2DfdTransfer : uint8_t
{
    KHR_DF_TRANSFER_UNSPECIFIED = 0u,
    KHR_DF_TRANSFER_LINEAR = 1u,
    KHR_DF_TRANSFER_SRGB = 2u,
};

enum TranscoderTargetFormat : uint8_t
{
    TargetFormat_RGBA8 = 0,          // 4 B/texel (R, G, B, A bytes)
    TargetFormat_BC3_RGBA = 1,       // S3TC DXT5 (16 B per 4x4 block)
    TargetFormat_BC3_DXT5nm = 2,     // DXT5nm normal map (X->Alpha, Y->Green, 16 B per 4x4 block)
    TargetFormat_ASTC_4x4_RGBA = 3,  // ASTC 4x4 LDR (16 B per 4x4 block, Metal/ADR-001b)
};

enum TranscodeStatus : uint8_t
{
    TranscodeStatus_Ok = 0,
    TranscodeStatus_InvalidArgument = 1,
    TranscodeStatus_InvalidMagic = 2,
    TranscodeStatus_TruncatedHeader = 3,
    TranscodeStatus_InvalidDimensions = 4,
    TranscodeStatus_InvalidLevelIndex = 5,
    TranscodeStatus_UnsupportedFormat = 6,
    TranscodeStatus_UnsupportedSupercompression = 7,
    TranscodeStatus_DecodeFailed = 8,
};

struct Ktx2LevelIndex
{
    uint64_t byteOffset = 0;
    uint64_t byteLength = 0;
    uint64_t uncompressedByteLength = 0;
};

struct Ktx2HeaderInfo
{
    uint32_t vkFormat = 0;
    uint32_t typeSize = 1;
    uint32_t pixelWidth = 0;
    uint32_t pixelHeight = 0;
    uint32_t pixelDepth = 0;
    uint32_t layerCount = 0;
    uint32_t faceCount = 1;
    uint32_t levelCount = 1;
    uint32_t supercompressionScheme = KTX2_SS_NONE;

    uint32_t dfdByteOffset = 0;
    uint32_t dfdByteLength = 0;
    uint32_t kvdByteOffset = 0;
    uint32_t kvdByteLength = 0;
    uint64_t sgdByteOffset = 0;
    uint64_t sgdByteLength = 0;

    uint8_t dfdColorModel = KHR_DF_MODEL_UNSPECIFIED;
    uint8_t dfdTransferFunction = KHR_DF_TRANSFER_UNSPECIFIED;
    bool isUastc = false;
    bool isBasisLz = false;
    bool isSrgb = false;
    bool isNormalMapHint = false;

    std::vector<Ktx2LevelIndex> levels;
};

struct TranscodedMipLevel
{
    uint32_t levelIndex = 0;
    uint32_t width = 0;         // Unpadded mip pixel width
    uint32_t height = 0;        // Unpadded mip pixel height
    uint32_t paddedWidth = 0;   // 4x4 block-aligned width for compressed targets (or width for RGBA8)
    uint32_t paddedHeight = 0;  // 4x4 block-aligned height for compressed targets (or height for RGBA8)
    float uScalePadded = 1.0f;  // width / paddedWidth
    float vScalePadded = 1.0f;  // height / paddedHeight
    std::vector<uint8_t> data;
};

// One-time transcoder table initialization (idempotent, thread-safe).
void TranscoderInit();

// Fast check for the 12-byte Khronos KTX2 file identifier.
bool IsKtx2Data(const uint8_t *data, size_t size);

// Parses and bounds-checks the KTX2 header, level index, and Data Format Descriptor (DFD).
TranscodeStatus ParseKtx2Header(
    const uint8_t *data, size_t size, Ktx2HeaderInfo &outInfo);

// Transcodes a single pre-baked mip level from a KTX2 buffer to the requested GPU format.
// Applies 4x4 edge-clamp block padding for compressed formats and populates unpadded UV ratios.
TranscodeStatus TranscodeKtx2Level(
    const uint8_t *data,
    size_t size,
    const Ktx2HeaderInfo &info,
    uint32_t levelIndex,
    TranscoderTargetFormat targetFormat,
    TranscodedMipLevel &outLevel);

// Convenience: transcodes all pre-baked mip levels (or up to `maxLevels` if non-zero).
TranscodeStatus TranscodeKtx2AllLevels(
    const uint8_t *data,
    size_t size,
    TranscoderTargetFormat targetFormat,
    Ktx2HeaderInfo &outInfo,
    std::vector<TranscodedMipLevel> &outLevels,
    uint32_t maxLevels = 0u);

// Direct RGBA8 -> GPU block encoders (with edge-clamp 4x4 padding) for PNG/synthetic assets.
bool EncodeRGBA8ToTarget(
    const uint8_t *rgbaPixels,
    uint32_t width,
    uint32_t height,
    TranscoderTargetFormat targetFormat,
    TranscodedMipLevel &outLevel);

// Block-level validators/decoders/encoders used for cross-transcoding and unit tests.
bool ValidateASTC4x4Block(const uint8_t block[16]);
void DecodeBC3BlockToRGBA8(const uint8_t block[16], uint8_t outRgba[64]);
void DecodeDXT5nmBlockToRGBA8(const uint8_t block[16], uint8_t outRgba[64]);
void DecodeASTC4x4BlockToRGBA8(const uint8_t block[16], uint8_t outRgba[64]);
void EncodeBC3BlockFromRGBA8(const uint8_t rgba[64], uint8_t outBlock[16]);
void EncodeDXT5nmBlockFromRGBA8(const uint8_t rgba[64], uint8_t outBlock[16]);
void EncodeASTC4x4BlockFromRGBA8(const uint8_t rgba[64], uint8_t outBlock[16]);

// Synthetic KTX2 container builders (for CC0 test fixtures and tooling).
struct SyntheticMipInput
{
    uint32_t width = 0;
    uint32_t height = 0;
    const uint8_t *rgbaPixels = nullptr; // width * height * 4 bytes (R, G, B, A)
};

// Builds a valid Khronos KTX2 buffer with KHR_DF_MODEL_UASTC (vkFormat=0) and pre-baked mips.
// If `wrapZstdRaw` is true, wraps each level in a valid Zstandard uncompressed frame (scheme=2).
bool BuildSyntheticKtx2Uastc(
    const SyntheticMipInput *mips,
    uint32_t mipCount,
    bool isSrgb,
    bool isNormalMap,
    bool wrapZstdRaw,
    std::vector<uint8_t> &outKtx2);

// Builds a valid Khronos KTX2 buffer storing uncompressed RGBA8 pre-baked mips.
bool BuildSyntheticKtx2Rgba8(
    const SyntheticMipInput *mips,
    uint32_t mipCount,
    bool isSrgb,
    std::vector<uint8_t> &outKtx2);

} // namespace basisu
