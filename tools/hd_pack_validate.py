#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# CrossUO Phase 4 / MOD-033 (ADR-003): Standalone HD Art Pack Validator CLI.
# Zero external dependencies (Python 3 stdlib only, PYTHONDONTWRITEBYTECODE=1-friendly).

import argparse
import json
import math
import os
import shutil
import struct
import sys
import tempfile
import zlib

KTX2_MAGIC = b"\xabKTX 20\xbb\r\n\x1a\n"
KTX2_HEADER_SIZE = 80
KTX2_LEVEL_INDEX_ENTRY_SIZE = 24

# Vulkan format constants matching crossuo/external/basisu/basisu_transcoder.h
VK_FORMAT_UNDEFINED = 0
VK_FORMAT_R8G8B8A8_UNORM = 37
VK_FORMAT_R8G8B8A8_SRGB = 43
VK_FORMAT_BC3_UNORM_BLOCK = 137
VK_FORMAT_BC3_SRGB_BLOCK = 138
VK_FORMAT_ASTC_4x4_UNORM_BLOCK = 157
VK_FORMAT_ASTC_4x4_SRGB_BLOCK = 158

# Khronos Data Format Descriptor (DFD) color models & transfer functions
KHR_DF_MODEL_RGBSDA = 1
KHR_DF_MODEL_BC3 = 130
KHR_DF_MODEL_ASTC = 162
KHR_DF_MODEL_ETC1S = 163
KHR_DF_MODEL_UASTC = 166

KHR_DF_TRANSFER_UNSPECIFIED = 0
KHR_DF_TRANSFER_LINEAR = 1
KHR_DF_TRANSFER_SRGB = 2

KTX2_SS_NONE = 0
KTX2_SS_BASISLZ = 1
KTX2_SS_ZSTANDARD = 2
KTX2_SS_ZLIB = 3

ALLOWED_KINDS = {"art", "land", "gump", "texmap", "light", "anim"}
ALLOWED_TEX_SCALES = {1, 2, 4}
ALLOWED_FORMATS = {"ktx2-uastc", "ktx2", "png32", "mixed"}
ALLOWED_ENTRY_KEYS = {
    "kind",
    "id",
    "group",
    "direction",
    "frame",
    "albedo",
    "normal",
    "emissive",
    "texScale",
    "normalFormat",
}

MAX_DIMENSION = 16384
UNIT_NORMAL_LEN_TOLERANCE = 0.14  # Accommodates 8-bit quantization around unit sphere
DXT5NM_ZERO_CH_TOLERANCE_5BIT = 1  # R5/B5 <= 1 quantum (<= 8/255) for DXT5nm packing
DXT5NM_ZERO_CH_TOLERANCE_8BIT = 3  # R8/B8 <= 3 for uncompressed DXT5nm-tagged RGBA8


def _align4(v):
    return (v + 3) & ~3


def _bc3_level_bytes(w, h):
    bx = max(1, (w + 3) // 4)
    by = max(1, (h + 3) // 4)
    return bx * by * 16


def _expected_mip_count(w, h):
    levels = 1
    mw, mh = w, h
    while mw > 1 or mh > 1:
        mw = max(1, mw >> 1)
        mh = max(1, mh >> 1)
        levels += 1
    return levels


def _is_int_strict(v):
    return isinstance(v, int) and not isinstance(v, bool)


def _is_safe_relative_path(rel):
    if not isinstance(rel, str) or not rel:
        return False
    if "\x00" in rel or "\\" in rel:
        return False
    if rel.startswith("/") or os.path.isabs(rel):
        return False
    if len(rel) >= 2 and rel[1] == ":":
        return False
    parts = rel.split("/")
    for part in parts:
        if part in ("", ".", ".."):
            return False
    return True


def _contains_forbidden_orm_token(path_str):
    base = os.path.basename(path_str).lower()
    stem, _ = os.path.splitext(base)
    return stem.endswith("_orm") or "_orm." in base or stem == "orm"


def _parse_asset_id(raw_id):
    if _is_int_strict(raw_id):
        return raw_id if raw_id >= 0 else None
    if isinstance(raw_id, str) and raw_id:
        try:
            val = int(raw_id, 16) if raw_id.lower().startswith("0x") else int(raw_id, 10)
            return val if val >= 0 else None
        except ValueError:
            return None
    return None


def _parse_ktx2_kvd(data, kvd_offset, kvd_length):
    kv = {}
    if kvd_length == 0:
        return kv
    end = kvd_offset + kvd_length
    if kvd_offset < KTX2_HEADER_SIZE or end > len(data):
        return kv
    pos = kvd_offset
    while pos + 4 <= end:
        kv_len = struct.unpack_from("<I", data, pos)[0]
        pos += 4
        if kv_len == 0 or pos + kv_len > end:
            break
        entry = data[pos : pos + kv_len]
        nul = entry.find(b"\x00")
        if nul > 0:
            key = entry[:nul].decode("utf-8", errors="replace")
            val = entry[nul + 1 :].rstrip(b"\x00").decode("utf-8", errors="replace")
            kv[key] = val
        pos += (kv_len + 3) & ~3
    return kv


def _validate_bc3_dxt5nm_level(level_bytes, w, h, label, errors):
    bx = max(1, (w + 3) // 4)
    by = max(1, (h + 3) // 4)
    expected = bx * by * 16
    if len(level_bytes) != expected:
        errors.append(
            f"{label}: BC3 DXT5nm mip byte length {len(level_bytes)} != expected {expected}"
        )
        return

    bad_rb_blocks = 0
    bad_norm_texels = 0
    total_blocks = bx * by
    for blk in range(total_blocks):
        off = blk * 16
        a0 = level_bytes[off]
        a1 = level_bytes[off + 1]
        alpha_bits = int.from_bytes(level_bytes[off + 2 : off + 8], "little")
        c0, c1, c_indices = struct.unpack_from("<HHI", level_bytes, off + 8)

        r0 = (c0 >> 11) & 0x1F
        g0 = (c0 >> 5) & 0x3F
        b0 = c0 & 0x1F
        r1 = (c1 >> 11) & 0x1F
        g1 = (c1 >> 5) & 0x3F
        b1 = c1 & 0x1F

        # ADR-003 DXT5nm contract: X -> Alpha, Y -> Green, R ~= 0 and B ~= 0.
        if (
            r0 > DXT5NM_ZERO_CH_TOLERANCE_5BIT
            or b0 > DXT5NM_ZERO_CH_TOLERANCE_5BIT
            or r1 > DXT5NM_ZERO_CH_TOLERANCE_5BIT
            or b1 > DXT5NM_ZERO_CH_TOLERANCE_5BIT
        ):
            bad_rb_blocks += 1

        # Build alpha palette (X channel)
        a_pal = [a0, a1, 0, 0, 0, 0, 0, 0]
        if a0 > a1:
            for k in range(1, 7):
                a_pal[k + 1] = ((7 - k) * a0 + k * a1 + 3) // 7
        else:
            for k in range(1, 5):
                a_pal[k + 1] = ((5 - k) * a0 + k * a1 + 2) // 5
            a_pal[6] = 0
            a_pal[7] = 255

        # Expand 6-bit green endpoints to 8-bit.
        # BC3 (DXT5) color blocks ALWAYS use 4-color interpolation regardless of c0 <= c1.
        g0_8 = (g0 << 2) | (g0 >> 4)
        g1_8 = (g1 << 2) | (g1 >> 4)
        g_pal = [
            g0_8,
            g1_8,
            (2 * g0_8 + g1_8 + 1) // 3,
            (g0_8 + 2 * g1_8 + 1) // 3,
        ]

        for t in range(16):
            ai = (alpha_bits >> (3 * t)) & 0x7
            ci = (c_indices >> (2 * t)) & 0x3
            nx = (a_pal[ai] / 255.0) * 2.0 - 1.0
            ny = (g_pal[ci] / 255.0) * 2.0 - 1.0
            xy2 = nx * nx + ny * ny
            if xy2 > 1.0 + 0.12:
                bad_norm_texels += 1

    if bad_rb_blocks > 0:
        errors.append(
            f"{label}: DXT5nm channel packing violation in {bad_rb_blocks}/{total_blocks} blocks "
            f"(expected R~=0 and B~=0; X->Alpha, Y->Green)"
        )
    if bad_norm_texels > 0:
        errors.append(
            f"{label}: DXT5nm normal XY magnitude exceeded unit disk in {bad_norm_texels} texels"
        )


def _validate_rgba8_normals(rgba_bytes, w, h, is_dxt5nm, label, errors):
    expected = w * h * 4
    if len(rgba_bytes) != expected:
        errors.append(
            f"{label}: uncompressed RGBA8 size {len(rgba_bytes)} != expected {expected}"
        )
        return

    bad_rb = 0
    bad_unit = 0
    bad_hemi = 0
    pixel_count = w * h
    for i in range(pixel_count):
        off = i * 4
        r = rgba_bytes[off]
        g = rgba_bytes[off + 1]
        b = rgba_bytes[off + 2]
        a = rgba_bytes[off + 3]
        if is_dxt5nm:
            if r > DXT5NM_ZERO_CH_TOLERANCE_8BIT or b > DXT5NM_ZERO_CH_TOLERANCE_8BIT:
                bad_rb += 1
            nx = (a / 255.0) * 2.0 - 1.0
            ny = (g / 255.0) * 2.0 - 1.0
            if nx * nx + ny * ny > 1.0 + 0.12:
                bad_unit += 1
        else:
            nx = (r / 255.0) * 2.0 - 1.0
            ny = (g / 255.0) * 2.0 - 1.0
            nz = (b / 255.0) * 2.0 - 1.0
            nlen = math.sqrt(nx * nx + ny * ny + nz * nz)
            if abs(nlen - 1.0) > UNIT_NORMAL_LEN_TOLERANCE:
                bad_unit += 1
            elif nz < -0.08:
                bad_hemi += 1

    if bad_rb > 0:
        errors.append(
            f"{label}: DXT5nm RGBA8 packing violation in {bad_rb}/{pixel_count} pixels "
            f"(expected R~=0, B~=0)"
        )
    if bad_unit > 0:
        errors.append(
            f"{label}: non-unit normal vectors in {bad_unit}/{pixel_count} pixels "
            f"(tolerance +/-{UNIT_NORMAL_LEN_TOLERANCE:.2f})"
        )
    if bad_hemi > 0:
        errors.append(
            f"{label}: inverted tangent-space Z normals in {bad_hemi}/{pixel_count} pixels"
        )


def _decode_png_rgba8(data, label, errors):
    if len(data) < 33 or data[:8] != b"\x89PNG\r\n\x1a\n":
        errors.append(f"{label}: invalid PNG signature")
        return None
    pos = 8
    width = 0
    height = 0
    bit_depth = 0
    color_type = 0
    idat_parts = []
    saw_iend = False
    while pos + 8 <= len(data):
        chunk_len, chunk_type = struct.unpack_from(">I4s", data, pos)
        pos += 8
        if pos + chunk_len + 4 > len(data):
            errors.append(f"{label}: truncated PNG chunk {chunk_type!r}")
            return None
        chunk_data = data[pos : pos + chunk_len]
        pos += chunk_len + 4  # skip CRC
        if chunk_type == b"IHDR":
            if chunk_len != 13:
                errors.append(f"{label}: invalid PNG IHDR length {chunk_len}")
                return None
            width, height, bit_depth, color_type, comp, filt, interlace = struct.unpack(
                ">IIBBBBB", chunk_data
            )
            if comp != 0 or filt != 0 or interlace != 0:
                errors.append(f"{label}: unsupported PNG compression/interlace")
                return None
            if bit_depth != 8 or color_type not in (2, 6):
                errors.append(
                    f"{label}: PNG must be 8-bit RGB/RGBA (got depth={bit_depth}, colorType={color_type})"
                )
                return None
        elif chunk_type == b"IDAT":
            idat_parts.append(chunk_data)
        elif chunk_type == b"IEND":
            saw_iend = True
            break

    if not saw_iend or width <= 0 or height <= 0 or width > MAX_DIMENSION or height > MAX_DIMENSION:
        errors.append(f"{label}: incomplete PNG or invalid dimensions ({width}x{height})")
        return None

    try:
        raw = zlib.decompress(b"".join(idat_parts))
    except zlib.error as exc:
        errors.append(f"{label}: corrupt PNG zlib stream: {exc}")
        return None

    bpp = 4 if color_type == 6 else 3
    stride = width * bpp
    expected_raw = height * (1 + stride)
    if len(raw) != expected_raw:
        errors.append(f"{label}: PNG decompressed byte length {len(raw)} != {expected_raw}")
        return None

    recon = bytearray(height * stride)
    for y in range(height):
        src_row_start = y * (1 + stride)
        ftype = raw[src_row_start]
        src = raw[src_row_start + 1 : src_row_start + 1 + stride]
        dst_off = y * stride
        prev_off = (y - 1) * stride
        for i in range(stride):
            x = src[i]
            a = recon[dst_off + i - bpp] if i >= bpp else 0
            b = recon[prev_off + i] if y > 0 else 0
            c = recon[prev_off + i - bpp] if (y > 0 and i >= bpp) else 0
            if ftype == 0:
                val = x
            elif ftype == 1:
                val = (x + a) & 0xFF
            elif ftype == 2:
                val = (x + b) & 0xFF
            elif ftype == 3:
                val = (x + ((a + b) >> 1)) & 0xFF
            elif ftype == 4:
                p = a + b - c
                pa = abs(p - a)
                pb = abs(p - b)
                pc = abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                val = (x + pr) & 0xFF
            else:
                errors.append(f"{label}: unsupported PNG filter type {ftype}")
                return None
            recon[dst_off + i] = val

    if bpp == 4:
        return width, height, bytes(recon)

    rgba = bytearray(width * height * 4)
    for i in range(width * height):
        rgba[i * 4 + 0] = recon[i * 3 + 0]
        rgba[i * 4 + 1] = recon[i * 3 + 1]
        rgba[i * 4 + 2] = recon[i * 3 + 2]
        rgba[i * 4 + 3] = 255
    return width, height, bytes(rgba)


def validate_ktx2_bytes(data, channel, label, errors, explicit_normal_format=None):
    if len(data) < len(KTX2_MAGIC) or data[: len(KTX2_MAGIC)] != KTX2_MAGIC:
        errors.append(f"{label}: invalid KTX2 magic bytes")
        return None
    if len(data) < KTX2_HEADER_SIZE:
        errors.append(f"{label}: truncated KTX2 header ({len(data)} < {KTX2_HEADER_SIZE})")
        return None

    (
        _magic,
        vk_format,
        type_size,
        width,
        height,
        depth,
        layer_count,
        face_count,
        level_count,
        supercompression,
        dfd_off,
        dfd_len,
        kvd_off,
        kvd_len,
        sgd_off,
        sgd_len,
    ) = struct.unpack_from("<12s13I2Q", data, 0)

    if width == 0 or height == 0 or width > MAX_DIMENSION or height > MAX_DIMENSION:
        errors.append(f"{label}: invalid KTX2 dimensions ({width}x{height})")
        return None
    if depth > 1 or layer_count > 1 or face_count not in (0, 1):
        errors.append(
            f"{label}: unsupported KTX2 3D/array/cubemap texture "
            f"(depth={depth}, layers={layer_count}, faces={face_count})"
        )
        return None
    if supercompression not in (KTX2_SS_NONE, KTX2_SS_BASISLZ, KTX2_SS_ZSTANDARD, KTX2_SS_ZLIB):
        errors.append(f"{label}: unsupported KTX2 supercompressionScheme={supercompression}")
        return None
    if type_size == 0:
        errors.append(f"{label}: invalid KTX2 typeSize=0")
        return None

    eff_levels = level_count if level_count > 0 else 1
    max_possible_levels = _expected_mip_count(width, height)
    if eff_levels > max_possible_levels:
        errors.append(
            f"{label}: KTX2 levelCount={eff_levels} exceeds max mip chain {max_possible_levels} "
            f"for {width}x{height}"
        )
        return None

    level_index_end = KTX2_HEADER_SIZE + eff_levels * KTX2_LEVEL_INDEX_ENTRY_SIZE
    if level_index_end > len(data):
        errors.append(f"{label}: truncated KTX2 level index")
        return None

    # Validate DFD block
    if dfd_off < level_index_end or dfd_len < 28 or dfd_off + dfd_len > len(data):
        errors.append(
            f"{label}: missing or out-of-bounds KTX2 DFD (offset={dfd_off}, length={dfd_len})"
        )
        return None

    dfd_total_size = struct.unpack_from("<I", data, dfd_off)[0]
    if dfd_total_size != dfd_len:
        errors.append(
            f"{label}: KTX2 DFD totalSize ({dfd_total_size}) != dfdByteLength ({dfd_len})"
        )
        return None

    word0, word1 = struct.unpack_from("<II", data, dfd_off + 4)
    vendor_id = word0 & 0x1FFFF
    descriptor_type = (word0 >> 17) & 0x7FFF
    version_number = word1 & 0xFFFF
    if vendor_id != 0 or descriptor_type != 0 or version_number != 2:
        errors.append(
            f"{label}: invalid KTX2 basic DFD header "
            f"(vendor={vendor_id}, type={descriptor_type}, ver={version_number})"
        )
        return None

    color_model = data[dfd_off + 12]
    transfer_fn = data[dfd_off + 14]
    block_w = data[dfd_off + 16] + 1
    block_h = data[dfd_off + 17] + 1

    is_compressed = False
    if vk_format == VK_FORMAT_UNDEFINED:
        if color_model not in (KHR_DF_MODEL_UASTC, KHR_DF_MODEL_ETC1S):
            errors.append(
                f"{label}: vkFormat=0 requires BasisU UASTC (166) or ETC1S (163) DFD "
                f"(got colorModel={color_model})"
            )
            return None
        if block_w != 4 or block_h != 4:
            errors.append(
                f"{label}: BasisU UASTC/ETC1S DFD must specify 4x4 texel blocks "
                f"(got {block_w}x{block_h})"
            )
            return None
        is_compressed = True
    elif vk_format in (VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB):
        if color_model != KHR_DF_MODEL_RGBSDA:
            errors.append(
                f"{label}: RGBA8 vkFormat={vk_format} expects RGBSDA DFD (got {color_model})"
            )
            return None
    elif vk_format in (VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_BC3_SRGB_BLOCK):
        if color_model != KHR_DF_MODEL_BC3 or block_w != 4 or block_h != 4:
            errors.append(
                f"{label}: BC3 vkFormat={vk_format} expects BC3 4x4 DFD "
                f"(got model={color_model}, block={block_w}x{block_h})"
            )
            return None
        is_compressed = True
    elif vk_format in (VK_FORMAT_ASTC_4x4_UNORM_BLOCK, VK_FORMAT_ASTC_4x4_SRGB_BLOCK):
        if color_model != KHR_DF_MODEL_ASTC or block_w != 4 or block_h != 4:
            errors.append(
                f"{label}: ASTC vkFormat={vk_format} expects ASTC 4x4 DFD "
                f"(got model={color_model}, block={block_w}x{block_h})"
            )
            return None
        is_compressed = True
    else:
        errors.append(f"{label}: unsupported KTX2 vkFormat={vk_format}")
        return None

    # Normal maps MUST use linear transfer function (never sRGB!)
    if channel == "normal":
        if transfer_fn == KHR_DF_TRANSFER_SRGB or vk_format in (
            VK_FORMAT_R8G8B8A8_SRGB,
            VK_FORMAT_BC3_SRGB_BLOCK,
            VK_FORMAT_ASTC_4x4_SRGB_BLOCK,
        ):
            errors.append(f"{label}: normal map (_n) must be linear, not sRGB")

    # Check KVD and SGD bounds
    if kvd_len > 0 and (kvd_off < level_index_end or kvd_off + kvd_len > len(data)):
        errors.append(f"{label}: out-of-bounds KTX2 KVD")
        return None
    if sgd_len > 0 and (sgd_off < level_index_end or sgd_off + sgd_len > len(data)):
        errors.append(f"{label}: out-of-bounds KTX2 SGD")
        return None

    kvd = _parse_ktx2_kvd(data, kvd_off, kvd_len)

    # Pre-baked mip chain integrity (ADR-003 §3.1 & §3.6 #4)
    if is_compressed and max(width, height) >= 8 and eff_levels < 2:
        errors.append(
            f"{label}: compressed HD KTX2 ({width}x{height}) missing pre-baked mip chain "
            f"(levelCount={eff_levels}; expected >= 2)"
        )

    levels = []
    ranges = []
    for m in range(eff_levels):
        off_idx = KTX2_HEADER_SIZE + m * KTX2_LEVEL_INDEX_ENTRY_SIZE
        byte_off, byte_len, uncomp_len = struct.unpack_from("<QQQ", data, off_idx)
        mip_w = max(1, width >> m)
        mip_h = max(1, height >> m)
        if byte_len == 0 or byte_off < level_index_end or byte_off + byte_len > len(data):
            errors.append(
                f"{label}: mip {m} ({mip_w}x{mip_h}) has invalid byte range "
                f"(offset={byte_off}, len={byte_len})"
            )
            return None
        if supercompression == KTX2_SS_NONE and byte_len != uncomp_len:
            errors.append(
                f"{label}: mip {m} supercompression=None requires byteLength ({byte_len}) == "
                f"uncompressedByteLength ({uncomp_len})"
            )
            return None

        # Verify 4x4 block-aligned byte sizing for compressed levels (and exact RGBA8 bytes)
        if is_compressed:
            if color_model in (KHR_DF_MODEL_UASTC, KHR_DF_MODEL_BC3, KHR_DF_MODEL_ASTC):
                expected_bytes = _bc3_level_bytes(mip_w, mip_h)
                if uncomp_len != expected_bytes:
                    errors.append(
                        f"{label}: mip {m} ({mip_w}x{mip_h}, padded {_align4(mip_w)}x{_align4(mip_h)}) "
                        f"uncompressedByteLength={uncomp_len} != 4x4 block size {expected_bytes}"
                    )
                    return None
        else:
            expected_bytes = mip_w * mip_h * 4
            if uncomp_len != expected_bytes:
                errors.append(
                    f"{label}: mip {m} ({mip_w}x{mip_h}) RGBA8 byte length {uncomp_len} != {expected_bytes}"
                )
                return None

        ranges.append((byte_off, byte_off + byte_len, m))
        levels.append((byte_off, byte_len, uncomp_len, mip_w, mip_h))

    # Ensure mip byte ranges do not overlap
    ranges.sort()
    for i in range(1, len(ranges)):
        if ranges[i][0] < ranges[i - 1][1]:
            errors.append(
                f"{label}: overlapping mip ranges between mip {ranges[i - 1][2]} and mip {ranges[i][2]}"
            )
            return None

    # Normal-channel packing & unit-length normal vector validation on mip 0
    if channel == "normal" and supercompression == KTX2_SS_NONE:
        mip0_off, mip0_len, _, mip0_w, mip0_h = levels[0]
        mip0_bytes = data[mip0_off : mip0_off + mip0_len]
        swizzle_tag = kvd.get("KTXswizzle", "").lower()
        fmt_tag = (explicit_normal_format or kvd.get("CrossUO_NormalFormat", "")).lower()
        is_dxt5nm_tagged = (
            fmt_tag == "dxt5nm"
            or swizzle_tag in ("ag11", "0g0r", "ag01", "ag10")
            or vk_format == VK_FORMAT_BC3_UNORM_BLOCK
        )
        if vk_format == VK_FORMAT_BC3_UNORM_BLOCK:
            _validate_bc3_dxt5nm_level(mip0_bytes, mip0_w, mip0_h, label, errors)
        elif vk_format == VK_FORMAT_R8G8B8A8_UNORM:
            _validate_rgba8_normals(mip0_bytes, mip0_w, mip0_h, is_dxt5nm_tagged, label, errors)

    return (width, height, eff_levels)


def validate_asset_file(pack_dir, rel_path, channel, label, errors, explicit_normal_format=None):
    if not _is_safe_relative_path(rel_path):
        errors.append(f"{label}: unsafe relative path {rel_path!r}")
        return None
    if _contains_forbidden_orm_token(rel_path):
        errors.append(f"{label}: forbidden _orm channel path {rel_path!r} (ADR-003 locks 3 arrays only)")
        return None

    root_real = os.path.realpath(pack_dir)
    full_path = os.path.realpath(os.path.join(pack_dir, rel_path))
    if not (full_path == root_real or full_path.startswith(root_real + os.sep)):
        errors.append(f"{label}: path escapes pack root ({rel_path!r})")
        return None
    if not os.path.isfile(full_path):
        errors.append(f"{label}: missing asset file {rel_path!r}")
        return None

    with open(full_path, "rb") as f:
        data = f.read()

    ext = os.path.splitext(rel_path)[1].lower()
    if ext == ".ktx2" or data.startswith(KTX2_MAGIC):
        info = validate_ktx2_bytes(
            data, channel, f"{label} ({rel_path})", errors, explicit_normal_format
        )
        return (info[0], info[1]) if info else None
    elif ext == ".png":
        decoded = _decode_png_rgba8(data, f"{label} ({rel_path})", errors)
        if decoded is None:
            return None
        w, h, rgba = decoded
        if channel == "normal":
            is_dxt5nm = (explicit_normal_format or "").lower() == "dxt5nm"
            _validate_rgba8_normals(rgba, w, h, is_dxt5nm, f"{label} ({rel_path})", errors)
        return (w, h)
    else:
        errors.append(f"{label}: unsupported asset extension {ext!r} for {rel_path!r}")
        return None


def validate_pack(pack_dir):
    errors = []
    warnings = []

    if not os.path.isdir(pack_dir):
        errors.append(f"pack directory does not exist: {pack_dir}")
        return errors, warnings

    # Reject any loose *_orm.* files anywhere in the pack directory (ADR-003 3-array lock)
    for dirpath, _dirnames, filenames in os.walk(pack_dir):
        for fn in filenames:
            if _contains_forbidden_orm_token(fn):
                rel = os.path.relpath(os.path.join(dirpath, fn), pack_dir)
                errors.append(
                    f"forbidden _orm asset on disk ({rel}): ADR-003 locks strictly 3 channels (albedo, _n, _e)"
                )

    manifest_path = os.path.join(pack_dir, "manifest.json")
    if not os.path.isfile(manifest_path):
        errors.append(f"missing manifest.json in {pack_dir}")
        return errors, warnings

    try:
        with open(manifest_path, "r", encoding="utf-8") as f:
            manifest = json.load(f)
    except Exception as exc:
        errors.append(f"failed to parse manifest.json: {exc}")
        return errors, warnings

    if not isinstance(manifest, dict):
        errors.append("manifest.json root must be a JSON object")
        return errors, warnings

    schema_ver = manifest.get("schemaVersion")
    if not _is_int_strict(schema_ver) or schema_ver != 1:
        errors.append(f"manifest.schemaVersion must be integer 1 (got {schema_ver!r})")

    pack_id = manifest.get("packId")
    if not isinstance(pack_id, str) or not pack_id.strip():
        errors.append("manifest.packId must be a non-empty string")

    default_scale = manifest.get("defaultTexScale", 1)
    if not _is_int_strict(default_scale) or default_scale not in ALLOWED_TEX_SCALES:
        errors.append(
            f"manifest.defaultTexScale must be an integer in {{1, 2, 4}} (got {default_scale!r})"
        )

    fmt = manifest.get("format", "ktx2-uastc")
    if not isinstance(fmt, str) or fmt not in ALLOWED_FORMATS:
        errors.append(f"manifest.format must be one of {sorted(ALLOWED_FORMATS)} (got {fmt!r})")

    entries = manifest.get("entries")
    if not isinstance(entries, list):
        errors.append("manifest.entries must be a JSON array")
        return errors, warnings

    for idx, entry in enumerate(entries):
        label = f"entries[{idx}]"
        if not isinstance(entry, dict):
            errors.append(f"{label}: entry must be a JSON object")
            continue

        for k in entry.keys():
            if k.lower() in ("orm", "_orm", "ormmap", "roughnessmetallic") or "_orm" in k.lower():
                errors.append(
                    f"{label}: forbidden key {k!r} (ADR-003 forbids a 4th _orm texture array)"
                )
            elif k not in ALLOWED_ENTRY_KEYS:
                warnings.append(f"{label}: unrecognized manifest key {k!r}")

        kind = entry.get("kind")
        if not isinstance(kind, str) or kind not in ALLOWED_KINDS:
            errors.append(f"{label}: invalid kind {kind!r} (allowed: {sorted(ALLOWED_KINDS)})")

        if _parse_asset_id(entry.get("id")) is None:
            errors.append(f"{label}: invalid id {entry.get('id')!r}")

        if "texScale" in entry:
            ts = entry["texScale"]
            if not _is_int_strict(ts) or ts not in ALLOWED_TEX_SCALES:
                errors.append(
                    f"{label}: texScale must be integer in {{1, 2, 4}} (got {ts!r})"
                )

        albedo_rel = entry.get("albedo")
        if not isinstance(albedo_rel, str) or not albedo_rel:
            errors.append(f"{label}: missing required 'albedo' path")
            continue

        albedo_dims = validate_asset_file(pack_dir, albedo_rel, "albedo", f"{label}.albedo", errors)

        normal_rel = entry.get("normal")
        if normal_rel is not None:
            if not isinstance(normal_rel, str):
                errors.append(f"{label}.normal must be a string path")
            else:
                norm_fmt = entry.get("normalFormat")
                norm_dims = validate_asset_file(
                    pack_dir, normal_rel, "normal", f"{label}.normal", errors, norm_fmt
                )
                if albedo_dims and norm_dims and albedo_dims != norm_dims:
                    errors.append(
                        f"{label}: normal dimensions {norm_dims} != albedo dimensions {albedo_dims}"
                    )

        emis_rel = entry.get("emissive")
        if emis_rel is not None:
            if not isinstance(emis_rel, str):
                errors.append(f"{label}.emissive must be a string path")
            else:
                emis_dims = validate_asset_file(
                    pack_dir, emis_rel, "emissive", f"{label}.emissive", errors
                )
                if albedo_dims and emis_dims and albedo_dims != emis_dims:
                    errors.append(
                        f"{label}: emissive dimensions {emis_dims} != albedo dimensions {albedo_dims}"
                    )

    return errors, warnings


# ---------------------------------------------------------------------------
# Synthetic Test Pack Generators for --self-test
# ---------------------------------------------------------------------------


def _build_basic_dfd(color_model, transfer_fn, block_w, block_h):
    # Minimal valid KTX2 basic DFD (44 bytes total: 4-byte totalSize + 24-byte header + 16-byte sample)
    total_size = 44
    desc_block_size = 40
    word0 = 0  # vendorId=0, descriptorType=0
    word1 = 2 | (desc_block_size << 16)  # versionNumber=2
    word2 = (
        (color_model & 0xFF)
        | (1 << 8)  # BT709 primaries
        | ((transfer_fn & 0xFF) << 16)
        | (0 << 24)
    )
    word3 = ((block_w - 1) & 0xFF) | (((block_h - 1) & 0xFF) << 8)
    bytes_plane = struct.pack("<8B", 16 if block_w == 4 else 4, 0, 0, 0, 0, 0, 0, 0)
    sample = struct.pack("<IIII", 0, 0, 0, 0xFFFFFFFF)
    return (
        struct.pack("<IIIII", total_size, word0, word1, word2, word3)
        + bytes_plane
        + sample
    )


def _encode_kvd(pairs):
    out = bytearray()
    for k, v in pairs:
        payload = k.encode("utf-8") + b"\x00" + v.encode("utf-8") + b"\x00"
        out += struct.pack("<I", len(payload))
        out += payload
        while len(out) % 4 != 0:
            out.append(0)
    return bytes(out)


def _build_ktx2(vk_format, color_model, transfer_fn, width, height, mip_payloads, kvd_pairs=None):
    eff_levels = len(mip_payloads)
    is_block = color_model in (KHR_DF_MODEL_UASTC, KHR_DF_MODEL_BC3, KHR_DF_MODEL_ASTC)
    dfd = _build_basic_dfd(color_model, transfer_fn, 4 if is_block else 1, 4 if is_block else 1)
    kvd = _encode_kvd(kvd_pairs) if kvd_pairs else b""

    level_index_size = eff_levels * KTX2_LEVEL_INDEX_ENTRY_SIZE
    dfd_off = KTX2_HEADER_SIZE + level_index_size
    kvd_off = dfd_off + len(dfd) if kvd else 0
    data_cursor = (dfd_off + len(dfd) + len(kvd) + 15) & ~15

    # KTX2 stores mip levels smallest-first or largest-first; level index maps each m -> offset
    level_entries = []
    blob = bytearray()
    for m, payload in enumerate(mip_payloads):
        while (data_cursor + len(blob)) % 16 != 0:
            blob.append(0)
        off = data_cursor + len(blob)
        blob += payload
        level_entries.append((off, len(payload), len(payload)))

    header = struct.pack(
        "<12s13I2Q",
        KTX2_MAGIC,
        vk_format,
        1,  # typeSize
        width,
        height,
        0,  # pixelDepth
        0,  # layerCount
        1,  # faceCount
        eff_levels,
        KTX2_SS_NONE,
        dfd_off,
        len(dfd),
        kvd_off,
        len(kvd),
        0,
        0,
    )
    lvl_idx = b"".join(struct.pack("<QQQ", o, l, u) for o, l, u in level_entries)
    pre_blob = header + lvl_idx + dfd + kvd
    pad = b"\x00" * (data_cursor - len(pre_blob))
    return pre_blob + pad + bytes(blob)


def _make_dxt5nm_bc3_block(nx_byte, ny_byte, bad_r5=0, bad_b5=0):
    g6 = (ny_byte * 63 + 127) // 255
    c0 = ((bad_r5 & 0x1F) << 11) | ((g6 & 0x3F) << 5) | (bad_b5 & 0x1F)
    return struct.pack("<BB6sHHI", nx_byte, nx_byte, b"\x00" * 6, c0, c0, 0)


def _make_png_rgba8(width, height, rgba_bytes):
    def _chunk(ctype, payload):
        crc = zlib.crc32(ctype + payload) & 0xFFFFFFFF
        return struct.pack(">I", len(payload)) + ctype + payload + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    raw = bytearray()
    stride = width * 4
    for y in range(height):
        raw.append(0)  # Filter None
        raw += rgba_bytes[y * stride : (y + 1) * stride]
    idat = zlib.compress(bytes(raw))
    return (
        b"\x89PNG\r\n\x1a\n"
        + _chunk(b"IHDR", ihdr)
        + _chunk(b"IDAT", idat)
        + _chunk(b"IEND", b"")
    )


def _write_file(base, rel, data):
    full = os.path.join(base, rel)
    os.makedirs(os.path.dirname(full), exist_ok=True)
    mode = "wb" if isinstance(data, (bytes, bytearray)) else "w"
    with open(full, mode) as f:
        f.write(data)


def run_self_test():
    tmp_root = tempfile.mkdtemp(prefix="xuo_hd_pack_validate_")
    try:
        # 1. Build a completely valid pack (UASTC + BC3 DXT5nm + RGBA8 normal + PNG32)
        valid_dir = os.path.join(tmp_root, "valid_pack")
        os.makedirs(valid_dir)

        # 8x8 UASTC albedo with 4 pre-baked mips (8x8, 4x4, 2x2, 1x1)
        uastc_mips = [
            b"\x00" * _bc3_level_bytes(8, 8),
            b"\x00" * _bc3_level_bytes(4, 4),
            b"\x00" * _bc3_level_bytes(2, 2),
            b"\x00" * _bc3_level_bytes(1, 1),
        ]
        _write_file(
            valid_dir,
            "art/100.ktx2",
            _build_ktx2(VK_FORMAT_UNDEFINED, KHR_DF_MODEL_UASTC, KHR_DF_TRANSFER_SRGB, 8, 8, uastc_mips),
        )
        # 8x8 BC3 DXT5nm normal map (tilted unit normal: nx=0.5->192, ny=0.0->128, R=0, B=0)
        dxt5nm_blk = _make_dxt5nm_bc3_block(192, 128, 0, 0)
        dxt5nm_mips = [
            dxt5nm_blk * 4,
            dxt5nm_blk * 1,
            dxt5nm_blk * 1,
            dxt5nm_blk * 1,
        ]
        _write_file(
            valid_dir,
            "art/100_n.ktx2",
            _build_ktx2(
                VK_FORMAT_BC3_UNORM_BLOCK,
                KHR_DF_MODEL_BC3,
                KHR_DF_TRANSFER_LINEAR,
                8,
                8,
                dxt5nm_mips,
                [("CrossUO_NormalFormat", "DXT5nm")],
            ),
        )
        # 8x8 UASTC emissive map
        _write_file(
            valid_dir,
            "art/100_e.ktx2",
            _build_ktx2(VK_FORMAT_UNDEFINED, KHR_DF_MODEL_UASTC, KHR_DF_TRANSFER_LINEAR, 8, 8, uastc_mips),
        )
        # 4x4 uncompressed RGBA8 KTX2 entry with unit-length normal (0.6, 0.0, 0.8) -> (204, 128, 230, 255)
        rgba_albedo = bytes([180, 140, 110, 255] * 16)
        rgba_normal = bytes([204, 128, 230, 255] * 16)
        rgba_emissive = bytes([255, 140, 40, 64] * 16)
        _write_file(
            valid_dir,
            "land/3.ktx2",
            _build_ktx2(VK_FORMAT_R8G8B8A8_SRGB, KHR_DF_MODEL_RGBSDA, KHR_DF_TRANSFER_SRGB, 4, 4, [rgba_albedo]),
        )
        _write_file(
            valid_dir,
            "land/3_n.ktx2",
            _build_ktx2(VK_FORMAT_R8G8B8A8_UNORM, KHR_DF_MODEL_RGBSDA, KHR_DF_TRANSFER_LINEAR, 4, 4, [rgba_normal]),
        )
        _write_file(
            valid_dir,
            "land/3_e.ktx2",
            _build_ktx2(VK_FORMAT_R8G8B8A8_UNORM, KHR_DF_MODEL_RGBSDA, KHR_DF_TRANSFER_LINEAR, 4, 4, [rgba_emissive]),
        )
        # 4x4 PNG32 entry with valid flat normal (128, 128, 255, 255)
        _write_file(valid_dir, "art/200.png", _make_png_rgba8(4, 4, rgba_albedo))
        _write_file(
            valid_dir, "art/200_n.png", _make_png_rgba8(4, 4, bytes([128, 128, 255, 255] * 16))
        )

        valid_manifest = {
            "schemaVersion": 1,
            "packId": "selftest-valid-pack",
            "defaultTexScale": 2,
            "format": "mixed",
            "entries": [
                {
                    "kind": "art",
                    "id": 100,
                    "albedo": "art/100.ktx2",
                    "normal": "art/100_n.ktx2",
                    "emissive": "art/100_e.ktx2",
                    "texScale": 2,
                },
                {
                    "kind": "land",
                    "id": "0x0003",
                    "albedo": "land/3.ktx2",
                    "normal": "land/3_n.ktx2",
                    "emissive": "land/3_e.ktx2",
                    "texScale": 4,
                },
                {
                    "kind": "art",
                    "id": 200,
                    "albedo": "art/200.png",
                    "normal": "art/200_n.png",
                    "texScale": 1,
                },
            ],
        }
        _write_file(valid_dir, "manifest.json", json.dumps(valid_manifest, indent=2))

        errs, warns = validate_pack(valid_dir)
        assert not errs, f"valid pack failed unexpectedly: {errs}"

        # Helper to run a mutated copy and assert an expected error substring
        def expect_failure(case_name, mutator, expected_substr):
            case_dir = os.path.join(tmp_root, case_name)
            shutil.copytree(valid_dir, case_dir)
            mutator(case_dir)
            c_errs, _ = validate_pack(case_dir)
            assert c_errs, f"negative case '{case_name}' unexpectedly passed!"
            joined = " | ".join(c_errs).lower()
            assert expected_substr.lower() in joined, (
                f"negative case '{case_name}' failed with wrong error: {c_errs} "
                f"(expected substring {expected_substr!r})"
            )

        # 2. Path traversal (..)
        def mut_traversal(d):
            m = json.loads(open(os.path.join(d, "manifest.json")).read())
            m["entries"][0]["albedo"] = "../outside.ktx2"
            _write_file(d, "manifest.json", json.dumps(m))

        expect_failure("bad_traversal", mut_traversal, "unsafe relative path")

        # 3. Absolute path
        def mut_abs(d):
            m = json.loads(open(os.path.join(d, "manifest.json")).read())
            m["entries"][0]["albedo"] = "/etc/passwd"
            _write_file(d, "manifest.json", json.dumps(m))

        expect_failure("bad_abspath", mut_abs, "unsafe relative path")

        # 4. Forbidden _orm manifest key & loose _orm file on disk
        def mut_orm_key(d):
            m = json.loads(open(os.path.join(d, "manifest.json")).read())
            m["entries"][0]["orm"] = "art/100_orm.ktx2"
            _write_file(d, "manifest.json", json.dumps(m))

        expect_failure("bad_orm_key", mut_orm_key, "forbidden key")

        def mut_orm_disk(d):
            _write_file(d, "art/100_orm.ktx2", b"dummy")

        expect_failure("bad_orm_disk", mut_orm_disk, "forbidden _orm")

        # 5. Non-integer / invalid texScale (3 and 2.5)
        def mut_scale_3(d):
            m = json.loads(open(os.path.join(d, "manifest.json")).read())
            m["entries"][0]["texScale"] = 3
            _write_file(d, "manifest.json", json.dumps(m))

        expect_failure("bad_scale_3", mut_scale_3, "texscale")

        def mut_scale_float(d):
            m = json.loads(open(os.path.join(d, "manifest.json")).read())
            m["entries"][0]["texScale"] = 2.5
            _write_file(d, "manifest.json", json.dumps(m))

        expect_failure("bad_scale_float", mut_scale_float, "texscale")

        # 6. Bad KTX2 magic
        def mut_bad_magic(d):
            _write_file(d, "art/100.ktx2", b"NOT_KTX2_DATA" + b"\x00" * 100)

        expect_failure("bad_magic", mut_bad_magic, "invalid ktx2 magic")

        # 7. Missing pre-baked mips on compressed 8x8 KTX2
        def mut_missing_mips(d):
            _write_file(
                d,
                "art/100.ktx2",
                _build_ktx2(
                    VK_FORMAT_UNDEFINED, KHR_DF_MODEL_UASTC, KHR_DF_TRANSFER_SRGB, 8, 8, [uastc_mips[0]]
                ),
            )

        expect_failure("bad_missing_mips", mut_missing_mips, "missing pre-baked mip chain")

        # 8. Bad 4x4 block byte size in compressed KTX2
        def mut_bad_block_size(d):
            bad_mips = [b"\x00" * 12, b"\x00" * 16]
            _write_file(
                d,
                "art/100.ktx2",
                _build_ktx2(VK_FORMAT_UNDEFINED, KHR_DF_MODEL_UASTC, KHR_DF_TRANSFER_SRGB, 8, 8, bad_mips),
            )

        expect_failure("bad_block_size", mut_bad_block_size, "4x4 block size")

        # 9. sRGB transfer function on _n normal map
        def mut_srgb_normal(d):
            _write_file(
                d,
                "land/3_n.ktx2",
                _build_ktx2(VK_FORMAT_R8G8B8A8_SRGB, KHR_DF_MODEL_RGBSDA, KHR_DF_TRANSFER_SRGB, 4, 4, [rgba_normal]),
            )

        expect_failure("bad_srgb_normal", mut_srgb_normal, "must be linear")

        # 10. Bad DXT5nm channel packing (R != 0 / B != 0 in BC3 _n)
        def mut_bad_dxt5nm(d):
            bad_blk = _make_dxt5nm_bc3_block(192, 128, bad_r5=24, bad_b5=20)
            _write_file(
                d,
                "art/100_n.ktx2",
                _build_ktx2(
                    VK_FORMAT_BC3_UNORM_BLOCK,
                    KHR_DF_MODEL_BC3,
                    KHR_DF_TRANSFER_LINEAR,
                    8,
                    8,
                    [bad_blk * 4, bad_blk, bad_blk, bad_blk],
                ),
            )

        expect_failure("bad_dxt5nm_rb", mut_bad_dxt5nm, "dxt5nm channel packing violation")

        # 11. Non-unit normal vector in uncompressed _n
        def mut_bad_unit_normal(d):
            zero_normals = bytes([128, 128, 128, 255] * 16)  # (0, 0, 0) length=0!
            _write_file(
                d,
                "land/3_n.ktx2",
                _build_ktx2(VK_FORMAT_R8G8B8A8_UNORM, KHR_DF_MODEL_RGBSDA, KHR_DF_TRANSFER_LINEAR, 4, 4, [zero_normals]),
            )

        expect_failure("bad_unit_normal", mut_bad_unit_normal, "non-unit normal vectors")

        # 12. Dimension mismatch between albedo and _n
        def mut_dim_mismatch(d):
            _write_file(
                d,
                "art/200_n.png",
                _make_png_rgba8(8, 8, bytes([128, 128, 255, 255] * 64)),
            )

        expect_failure("bad_dim_mismatch", mut_dim_mismatch, "normal dimensions")

        print(
            "hd_pack_validate.py --self-test PASSED "
            "(1 valid pack + 12 defect checks verified cleanly)"
        )
        return 0
    finally:
        shutil.rmtree(tmp_root, ignore_errors=True)


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="CrossUO ADR-003 HD Art Pack Validator (3-array albedo/_n/_e contract)"
    )
    parser.add_argument("pack_dir", nargs="?", help="Path to HD art pack directory containing manifest.json")
    parser.add_argument(
        "--self-test",
        action="store_true",
        help="Run built-in synthetic pack validation tests in a temporary directory",
    )
    args = parser.parse_args(argv)

    if args.self_test:
        return run_self_test()

    if not args.pack_dir:
        parser.print_usage(sys.stderr)
        return 2

    errors, warnings = validate_pack(args.pack_dir)
    for w in warnings:
        print(f"WARNING: {w}", file=sys.stderr)
    for e in errors:
        print(f"ERROR: {e}", file=sys.stderr)

    if errors:
        print(
            f"FAILED: {len(errors)} error(s), {len(warnings)} warning(s) in {args.pack_dir}",
            file=sys.stderr,
        )
        return 1

    print(f"OK: HD pack valid ({len(warnings)} warning(s)) in {args.pack_dir}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
