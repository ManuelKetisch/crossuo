#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Automated 4x Neural + PBR (_n Normal, _e Emissive/Roughness) Art Pipeline for CrossUO HD-2D.

Extracts UO terrain texmaps (texmaps.mul), land diamonds & static art sprites
(artLegacyMUL.uop or art.mul), reads tiledata.mul material flags/names, runs a
local PyTorch MPS/CPU RRDBNet 4x upscaler (4x-UltraSharp / RealESRGAN_x4plus),
synthesizes material-tuned multi-scale tangent-space _n normal maps and selective
HDR _e emissive+roughness maps, and writes an ADR-003 manifest.json verified by
crossuo/tools/hd_pack_validate.py.
"""

import argparse
import collections
import json
import math
import os
import re
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path

import numpy as np
from PIL import Image
from scipy.ndimage import (
    convolve,
    distance_transform_edt,
    gaussian_filter,
    map_coordinates,
    maximum_filter,
    minimum_filter,
)

try:
    import torch
    import torch.nn as nn
    import torch.nn.functional as F
except ImportError:
    torch = None
    nn = None
    F = None


# ---------------------------------------------------------------------------
# UO TileData Flag Masks (High Seas 7.0.9+ 64-bit Flags)
# ---------------------------------------------------------------------------
TDF_BACKGROUND = 0x00000001
TDF_WEAPON = 0x00000002
TDF_TRANSPARENT = 0x00000004
TDF_TRANSLUCENT = 0x00000008
TDF_WALL = 0x00000010
TDF_DAMAGING = 0x00000020
TDF_IMPASSABLE = 0x00000040
TDF_WET = 0x00000080
TDF_SURFACE = 0x00000200
TDF_BRIDGE = 0x00000400
TDF_WINDOW = 0x00001000
TDF_NOSHOOT = 0x00002000
TDF_FOLIAGE = 0x00020000
TDF_LIGHTSOURCE = 0x00800000
TDF_ROOF = 0x10000000

MYP_MAGIC = 0x0050594D
MAX_LAND_COUNT = 0x4000
MAP0_WIDTH = 7168
MAP0_HEIGHT = 4096
MAP0_BLOCKS_X = MAP0_WIDTH // 8
MAP0_BLOCKS_Y = MAP0_HEIGHT // 8
UOP_MAP_CHUNK_BYTES = 0xC4000  # 4096 blocks * 196 bytes


# ---------------------------------------------------------------------------
# Exact uo_jenkins_hash matching crossuo/common/checksum.h
# ---------------------------------------------------------------------------
def uo_jenkins_hash(s: str) -> int:
    data = s.encode("ascii")
    l = len(data)
    m = 0xFFFFFFFF
    eax = ecx = edx = 0
    ebx = edi = esi = (l + 0xDEADBEEF) & m

    i = 0
    while i + 12 < l:
        edi = (((data[i + 7] << 24) | (data[i + 6] << 16) | (data[i + 5] << 8) | data[i + 4]) + edi) & m
        esi = (((data[i + 11] << 24) | (data[i + 10] << 16) | (data[i + 9] << 8) | data[i + 8]) + esi) & m
        edx = (((data[i + 3] << 24) | (data[i + 2] << 16) | (data[i + 1] << 8) | data[i]) - esi) & m

        edx = (((edx + ebx) & m) ^ (esi >> 28) ^ ((esi << 4) & m)) & m
        esi = (esi + edi) & m
        edi = (((edi - edx) & m) ^ (edx >> 26) ^ ((edx << 6) & m)) & m
        edx = (edx + esi) & m
        esi = (((esi - edi) & m) ^ (edi >> 24) ^ ((edi << 8) & m)) & m
        edi = (edi + edx) & m
        ebx = (((edx - esi) & m) ^ (esi >> 16) ^ ((esi << 16) & m)) & m
        esi = (esi + edi) & m
        edi = (((edi - ebx) & m) ^ (ebx >> 13) ^ ((ebx << 19) & m)) & m
        ebx = (ebx + esi) & m
        esi = (((esi - edi) & m) ^ (edi >> 28) ^ ((edi << 4) & m)) & m
        edi = (edi + ebx) & m
        i += 12

    rem = l - i
    if rem > 0:
        if rem >= 12:
            esi = (esi + (data[i + 11] << 24)) & m
        if rem >= 11:
            esi = (esi + (data[i + 10] << 16)) & m
        if rem >= 10:
            esi = (esi + (data[i + 9] << 8)) & m
        if rem >= 9:
            esi = (esi + data[i + 8]) & m
        if rem >= 8:
            edi = (edi + (data[i + 7] << 24)) & m
        if rem >= 7:
            edi = (edi + (data[i + 6] << 16)) & m
        if rem >= 6:
            edi = (edi + (data[i + 5] << 8)) & m
        if rem >= 5:
            edi = (edi + data[i + 4]) & m
        if rem >= 4:
            ebx = (ebx + (data[i + 3] << 24)) & m
        if rem >= 3:
            ebx = (ebx + (data[i + 2] << 16)) & m
        if rem >= 2:
            ebx = (ebx + (data[i + 1] << 8)) & m
        if rem >= 1:
            ebx = (ebx + data[i]) & m

        esi = ((esi ^ edi) - ((edi >> 18) ^ ((edi << 14) & m))) & m
        ecx = ((esi ^ ebx) - ((esi >> 21) ^ ((esi << 11) & m))) & m
        edi = ((edi ^ ecx) - ((ecx >> 7) ^ ((ecx << 25) & m))) & m
        esi = ((esi ^ edi) - ((edi >> 16) ^ ((edi << 16) & m))) & m
        edx = ((esi ^ ecx) - ((esi >> 28) ^ ((esi << 4) & m))) & m
        edi = ((edi ^ edx) - ((edx >> 18) ^ ((edx << 14) & m))) & m
        eax = ((esi ^ edi) - ((edi >> 8) ^ ((edi << 24) & m))) & m
        return (edi << 32) | eax

    return (esi << 32) | eax


# ---------------------------------------------------------------------------
# UO Archive Readers (UOP, MUL, TileData, Map0, Statics0)
# ---------------------------------------------------------------------------
class UopArchive:
    def __init__(self, path: Path):
        self.path = Path(path)
        self.data = self.path.read_bytes()
        self.entries = {}
        magic, version, _sig, next_off, _cap, _cnt, _sec_cnt, _u1, _u2 = struct.unpack_from(
            "<IIIQIIIII", self.data, 0
        )
        if magic != MYP_MAGIC:
            raise ValueError(f"{path}: invalid MYP magic 0x{magic:08x}")
        while next_off != 0 and next_off + 12 <= len(self.data):
            file_count, next_section = struct.unpack_from("<IQ", self.data, next_off)
            pos = next_off + 12
            for _ in range(file_count):
                if pos + 34 > len(self.data):
                    break
                off, meta_sz, comp_sz, decomp_sz, h, _chk, flags = struct.unpack_from(
                    "<QIIIQIH", self.data, pos
                )
                pos += 34
                if off != 0 and comp_sz > 0 and h != 0:
                    self.entries[h] = (off + meta_sz, comp_sz, decomp_sz, flags)
            next_off = next_section

    def get_by_name(self, name: str):
        entry = self.entries.get(uo_jenkins_hash(name))
        if entry is None:
            return None
        off, comp_sz, _decomp_sz, flags = entry
        raw = self.data[off : off + comp_sz]
        if flags == 1:
            return zlib.decompress(raw)
        return raw


def load_tiledata(path: Path):
    buf = path.read_bytes()
    # High Seas >= 7.0.9: 512 land groups * 964 bytes = 493,568 bytes
    # Static group size = 1316 bytes (4-byte header + 32 * 41-byte entries)
    land_group_sz = 964
    static_group_sz = 1316
    is_new = len(buf) >= 512 * land_group_sz + static_group_sz and (
        (len(buf) - 512 * land_group_sz) % static_group_sz == 0
    )
    land_tiles = []
    static_tiles = []
    pos = 0
    if is_new:
        for _ in range(512):
            pos += 4
            for _ in range(32):
                flags, tex_id = struct.unpack_from("<QH", buf, pos)
                name = buf[pos + 10 : pos + 30].split(b"\x00", 1)[0].decode("latin1", errors="ignore").strip()
                land_tiles.append((flags, tex_id, name))
                pos += 30
        static_groups = min(2048, (len(buf) - pos) // static_group_sz)
        for _ in range(static_groups):
            pos += 4
            for _ in range(32):
                flags = struct.unpack_from("<Q", buf, pos)[0]
                height = buf[pos + 20]
                name = buf[pos + 21 : pos + 41].split(b"\x00", 1)[0].decode("latin1", errors="ignore").strip()
                static_tiles.append((flags, height, name))
                pos += 41
    else:
        for _ in range(512):
            pos += 4
            for _ in range(32):
                flags, tex_id = struct.unpack_from("<IH", buf, pos)
                name = buf[pos + 6 : pos + 26].split(b"\x00", 1)[0].decode("latin1", errors="ignore").strip()
                land_tiles.append((flags, tex_id, name))
                pos += 26
        static_groups = min(2048, (len(buf) - pos) // 1188)
        for _ in range(static_groups):
            pos += 4
            for _ in range(32):
                flags = struct.unpack_from("<I", buf, pos)[0]
                height = buf[pos + 16]
                name = buf[pos + 17 : pos + 37].split(b"\x00", 1)[0].decode("latin1", errors="ignore").strip()
                static_tiles.append((flags, height, name))
                pos += 37
    return land_tiles, static_tiles


def rgb555_to_rgba8(arr_u16: np.ndarray, opaque_all: bool = False) -> np.ndarray:
    r = ((((arr_u16 >> 10) & 0x1F).astype(np.uint32) * 255 + 15) // 31).astype(np.uint8)
    g = ((((arr_u16 >> 5) & 0x1F).astype(np.uint32) * 255 + 15) // 31).astype(np.uint8)
    b = (((arr_u16 & 0x1F).astype(np.uint32) * 255 + 15) // 31).astype(np.uint8)
    if opaque_all:
        a = np.full(arr_u16.shape, 255, dtype=np.uint8)
    else:
        a = np.where(arr_u16 != 0, 255, 0).astype(np.uint8)
    return np.stack([r, g, b, a], axis=-1)


class UOArtExtractor:
    def __init__(self, data_dir: Path):
        self.data_dir = Path(data_dir)
        self.land_meta, self.static_meta = load_tiledata(self.data_dir / "tiledata.mul")
        self.texidx = (self.data_dir / "texidx.mul").read_bytes()
        self.texmaps = (self.data_dir / "texmaps.mul").read_bytes()

        art_uop = self.data_dir / "artLegacyMUL.uop"
        if art_uop.is_file():
            self.art_uop = UopArchive(art_uop)
            self.art_idx = None
            self.art_mul = None
        else:
            self.art_uop = None
            self.art_idx = (self.data_dir / "artidx.mul").read_bytes()
            self.art_mul = (self.data_dir / "art.mul").read_bytes()

    def _raw_art_entry(self, full_id: int):
        if self.art_uop is not None:
            return self.art_uop.get_by_name(f"build/artlegacymul/{full_id:08d}.tga")
        off = full_id * 12
        if off + 12 > len(self.art_idx):
            return None
        pos, sz, _extra = struct.unpack_from("<III", self.art_idx, off)
        if pos == 0xFFFFFFFF or sz == 0 or sz == 0xFFFFFFFF or pos + sz > len(self.art_mul):
            return None
        return self.art_mul[pos : pos + sz]

    def extract_texmap(self, tex_id: int):
        off = tex_id * 12
        if off + 12 > len(self.texidx):
            return None
        pos, sz, _extra = struct.unpack_from("<III", self.texidx, off)
        if pos == 0xFFFFFFFF or sz not in (0x2000, 0x8000) or pos + sz > len(self.texmaps):
            return None
        dim = 64 if sz == 0x2000 else 128
        raw = np.frombuffer(self.texmaps, dtype="<u2", count=dim * dim, offset=pos).reshape(dim, dim)
        return rgb555_to_rgba8(raw, opaque_all=True)

    def extract_land(self, land_id: int):
        raw_bytes = self._raw_art_entry(land_id)
        # 22 top rows (2+4+...+44 = 506) + 22 bottom rows (44+42+...+2 = 506) = 1012 u16 pixels
        if raw_bytes is None or len(raw_bytes) < 1012 * 2:
            return None
        vals = np.frombuffer(raw_bytes, dtype="<u2", count=1012)
        grid = np.zeros((44, 44), dtype=np.uint16)
        idx = 0
        for row in range(22):
            start = 22 - (row + 1)
            length = (row + 1) * 2
            grid[row, start : start + length] = vals[idx : idx + length]
            idx += length
        for row in range(22):
            start = row
            length = (22 - row) * 2
            grid[row + 22, start : start + length] = vals[idx : idx + length]
            idx += length
        if not np.any(grid != 0):
            return None
        return rgb555_to_rgba8(grid, opaque_all=False)

    def extract_static(self, art_id: int):
        raw_bytes = self._raw_art_entry(MAX_LAND_COUNT + art_id)
        if raw_bytes is None or len(raw_bytes) < 10:
            return None
        _flag, w, h = struct.unpack_from("<IHH", raw_bytes, 0)
        if w == 0 or h == 0 or w >= 1024 or h * 2 > 5120:
            return None
        header_end = 8 + h * 2
        if header_end > len(raw_bytes):
            return None
        line_offsets = struct.unpack_from(f"<{h}H", raw_bytes, 8)
        grid = np.zeros((h, w), dtype=np.uint16)
        total_bytes = len(raw_bytes)
        for y in range(h):
            p = header_end + line_offsets[y] * 2
            x = 0
            while p + 4 <= total_bytes:
                xoffs, run = struct.unpack_from("<HH", raw_bytes, p)
                p += 4
                if xoffs == 0 and run == 0:
                    break
                x += xoffs
                if x + run > w or p + run * 2 > total_bytes:
                    return None
                row_vals = np.frombuffer(raw_bytes, dtype="<u2", count=run, offset=p)
                grid[y, x : x + run] = row_vals
                x += run
                p += run * 2
        if not np.any(grid != 0):
            return None
        # Cursor border strip matching uodata_reader.cpp
        if (0x2053 <= art_id <= 0x2062) or (0x206A <= art_id <= 0x2079):
            grid[0, :] = 0
            grid[-1, :] = 0
            grid[:, 0] = 0
            grid[:, -1] = 0
        return rgb555_to_rgba8(grid, opaque_all=False)


def scan_region_usage(data_dir: Path, extractor: UOArtExtractor, x0: int, y0: int, x1: int, y1: int, core_box=None):
    """Rank texmap, land, and static art IDs by frequency inside a Felucca/Trammel region."""
    map_uop_path = data_dir / "map0LegacyMUL.uop"
    map_mul_path = data_dir / "map0.mul"
    staidx_path = data_dir / "staidx0.mul"
    statics_path = data_dir / "statics0.mul"

    map_uop = UopArchive(map_uop_path) if map_uop_path.is_file() else None
    map_mul = map_mul_path.read_bytes() if (map_uop is None and map_mul_path.is_file()) else None
    staidx = staidx_path.read_bytes() if staidx_path.is_file() else b""
    statics = statics_path.read_bytes() if statics_path.is_file() else b""

    chunk_cache = {}
    land_counts = collections.Counter()
    texmap_counts = collections.Counter()
    art_counts = collections.Counter()

    bx0 = max(0, x0 // 8)
    bx1 = min(MAP0_BLOCKS_X - 1, x1 // 8)
    by0 = max(0, y0 // 8)
    by1 = min(MAP0_BLOCKS_Y - 1, y1 // 8)

    for bx in range(bx0, bx1 + 1):
        for by in range(by0, by1 + 1):
            block_idx = bx * MAP0_BLOCKS_Y + by
            tx_center = bx * 8 + 4
            ty_center = by * 8 + 4
            weight = 1
            if core_box is not None:
                cx0, cy0, cx1, cy1 = core_box
                if cx0 <= tx_center <= cx1 and cy0 <= ty_center <= cy1:
                    weight = 6

            # Read 196-byte MAP_BLOCK (4-byte header + 64 * 3-byte MAP_CELLS)
            block_bytes = None
            if map_uop is not None:
                byte_off = block_idx * 196
                chunk_id = byte_off // UOP_MAP_CHUNK_BYTES
                in_chunk = byte_off % UOP_MAP_CHUNK_BYTES
                if chunk_id not in chunk_cache:
                    chunk_cache[chunk_id] = map_uop.get_by_name(f"build/map0legacymul/{chunk_id:08d}.dat")
                chunk = chunk_cache[chunk_id]
                if chunk is not None and in_chunk + 196 <= len(chunk):
                    block_bytes = chunk[in_chunk : in_chunk + 196]
            elif map_mul is not None:
                byte_off = block_idx * 196
                if byte_off + 196 <= len(map_mul):
                    block_bytes = map_mul[byte_off : byte_off + 196]

            if block_bytes is not None:
                for cell in range(64):
                    tile_id = struct.unpack_from("<H", block_bytes, 4 + cell * 3)[0]
                    if tile_id == 0 or tile_id >= len(extractor.land_meta):
                        continue
                    land_counts[tile_id] += weight
                    tex_id = extractor.land_meta[tile_id][1]
                    if tex_id != 0:
                        texmap_counts[tex_id] += weight

            # Read statics block
            idx_off = block_idx * 12
            if idx_off + 12 <= len(staidx):
                s_pos, s_len, _s_extra = struct.unpack_from("<III", staidx, idx_off)
                if s_pos != 0xFFFFFFFF and s_len > 0 and s_len != 0xFFFFFFFF and s_pos + s_len <= len(statics):
                    count = s_len // 7
                    for i in range(count):
                        art_id = struct.unpack_from("<H", statics, s_pos + i * 7)[0]
                        if art_id != 0:
                            art_counts[art_id] += weight

    return texmap_counts, land_counts, art_counts


# ---------------------------------------------------------------------------
# Pure-PyTorch RRDBNet 4x Upscaler (4x-UltraSharp / RealESRGAN_x4plus)
# ---------------------------------------------------------------------------
if nn is not None:
    class ResidualDenseBlock(nn.Module):
        def __init__(self, nf=64, gc=32):
            super().__init__()
            self.conv1 = nn.Conv2d(nf, gc, 3, 1, 1)
            self.conv2 = nn.Conv2d(nf + gc, gc, 3, 1, 1)
            self.conv3 = nn.Conv2d(nf + 2 * gc, gc, 3, 1, 1)
            self.conv4 = nn.Conv2d(nf + 3 * gc, gc, 3, 1, 1)
            self.conv5 = nn.Conv2d(nf + 4 * gc, nf, 3, 1, 1)
            self.lrelu = nn.LeakyReLU(0.2, inplace=True)

        def forward(self, x):
            x1 = self.lrelu(self.conv1(x))
            x2 = self.lrelu(self.conv2(torch.cat((x, x1), 1)))
            x3 = self.lrelu(self.conv3(torch.cat((x, x1, x2), 1)))
            x4 = self.lrelu(self.conv4(torch.cat((x, x1, x2, x3), 1)))
            x5 = self.conv5(torch.cat((x, x1, x2, x3, x4), 1))
            return x5 * 0.2 + x

    class RRDB(nn.Module):
        def __init__(self, nf=64, gc=32):
            super().__init__()
            self.rdb1 = ResidualDenseBlock(nf, gc)
            self.rdb2 = ResidualDenseBlock(nf, gc)
            self.rdb3 = ResidualDenseBlock(nf, gc)

        def forward(self, x):
            out = self.rdb1(x)
            out = self.rdb2(out)
            out = self.rdb3(out)
            return out * 0.2 + x

    class RRDBNet(nn.Module):
        def __init__(self, in_nc=3, out_nc=3, nf=64, nb=23, gc=32):
            super().__init__()
            self.conv_first = nn.Conv2d(in_nc, nf, 3, 1, 1)
            self.body = nn.Sequential(*[RRDB(nf, gc) for _ in range(nb)])
            self.conv_body = nn.Conv2d(nf, nf, 3, 1, 1)
            self.conv_up1 = nn.Conv2d(nf, nf, 3, 1, 1)
            self.conv_up2 = nn.Conv2d(nf, nf, 3, 1, 1)
            self.conv_hr = nn.Conv2d(nf, nf, 3, 1, 1)
            self.conv_last = nn.Conv2d(nf, out_nc, 3, 1, 1)
            self.lrelu = nn.LeakyReLU(0.2, inplace=True)

        def forward(self, x):
            feat = self.conv_first(x)
            body_feat = self.conv_body(self.body(feat))
            feat = feat + body_feat
            feat = self.lrelu(self.conv_up1(F.interpolate(feat, scale_factor=2, mode="nearest")))
            feat = self.lrelu(self.conv_up2(F.interpolate(feat, scale_factor=2, mode="nearest")))
            return self.conv_last(self.lrelu(self.conv_hr(feat)))


def remap_esrgan_state_dict(sd: dict) -> dict:
    if isinstance(sd, dict) and ("params_ema" in sd or "params" in sd):
        sd = sd.get("params_ema", sd.get("params"))
    if "conv_first.weight" in sd:
        return sd
    mapped = {}
    for k, v in sd.items():
        nk = k
        if nk.startswith("model.0."):
            nk = nk.replace("model.0.", "conv_first.")
        elif nk.startswith("model.1.sub.23."):
            nk = nk.replace("model.1.sub.23.", "conv_body.")
        elif nk.startswith("model.1.sub."):
            m = re.match(r"^model\.1\.sub\.(\d+)\.RDB(\d+)\.conv(\d+)\.0\.(weight|bias)$", nk)
            if m:
                blk, rdb, conv, wb = m.groups()
                nk = f"body.{blk}.rdb{rdb}.conv{conv}.{wb}"
        elif nk.startswith("model.3."):
            nk = nk.replace("model.3.", "conv_up1.")
        elif nk.startswith("model.6."):
            nk = nk.replace("model.6.", "conv_up2.")
        elif nk.startswith("model.8."):
            nk = nk.replace("model.8.", "conv_hr.")
        elif nk.startswith("model.10."):
            nk = nk.replace("model.10.", "conv_last.")
        mapped[nk] = v
    return mapped


class NeuralUpscaler:
    def __init__(self, model_path: Path, device_pref: str = "auto"):
        if torch is None:
            raise RuntimeError("PyTorch is required for neural 4x upscaling.")
        if device_pref == "auto":
            if torch.backends.mps.is_available():
                self.device = torch.device("mps")
            else:
                self.device = torch.device("cpu")
        else:
            self.device = torch.device(device_pref)

        sd = torch.load(str(model_path), map_location="cpu", weights_only=True)
        sd = remap_esrgan_state_dict(sd)
        self.model = RRDBNet(in_nc=3, out_nc=3, nf=64, nb=23, gc=32)
        self.model.load_state_dict(sd, strict=True)
        self.model.eval()
        # Use float16 on MPS for blazing fast throughput on Apple Silicon
        self.use_fp16 = self.device.type == "mps"
        if self.use_fp16:
            self.model = self.model.half()
        self.model = self.model.to(self.device)

    @torch.inference_mode()
    def upscale_rgb(
        self,
        rgb_u8: np.ndarray,
        tile_wrap: bool = False,
        pad: int = 16,
        pad_mode: str = "edge",
    ) -> np.ndarray:
        """4x neural upscale. Uses circular wrap-padding for seamless periodic tiles,
        reflect-padding for directional transitions, or edge-padding for sprites."""
        h, w, _ = rgb_u8.shape
        if tile_wrap:
            p = min(pad, h, w)
            padded = np.pad(rgb_u8, ((p, p), (p, p), (0, 0)), mode="wrap")
        elif pad_mode == "reflect" and h > 1 and w > 1:
            p = min(pad, h - 1, w - 1)
            padded = np.pad(rgb_u8, ((p, p), (p, p), (0, 0)), mode="reflect")
        else:
            p = pad
            padded = np.pad(rgb_u8, ((p, p), (p, p), (0, 0)), mode="edge")

        ten = torch.from_numpy(padded.astype(np.float32) / 255.0).permute(2, 0, 1).unsqueeze(0)
        if self.use_fp16:
            ten = ten.half()
        ten = ten.to(self.device)
        out = self.model(ten).float().clamp(0.0, 1.0)[0].permute(1, 2, 0).cpu().numpy()
        p4 = p * 4
        cropped = out[p4 : p4 + h * 4, p4 : p4 + w * 4, :]
        return np.round(cropped * 255.0).astype(np.uint8)


# ---------------------------------------------------------------------------
# Halo-Free Alpha Handling, Land Diamond Projection & Material-Aware _n / _e Maps
# ---------------------------------------------------------------------------
def dilate_rgb_into_transparent(rgba: np.ndarray, iters: int = 16) -> np.ndarray:
    """Inpaint opaque sprite edge colors into ALL transparent pixels (infinite radius via EDT)
    so neural convs, GPU bilinear sampling, and multi-scale normal filters NEVER bleed black halos."""
    alpha = rgba[:, :, 3]
    opaque = alpha > 0
    if np.all(opaque) or not np.any(opaque):
        return rgba[:, :, :3].copy()

    # Exact nearest-opaque-texel propagation across the entire image in one C call (0 black corners!)
    _, (iy, ix) = distance_transform_edt(~opaque, return_indices=True)
    rgb = rgba[iy, ix, :3].astype(np.float32)

    # Smooth exterior Voronoi seams gently (strictly keeping opaque pixels 100% untouched)
    smooth_passes = min(max(iters // 4, 2), 4)
    k = np.array([[1.0, 2.0, 1.0], [2.0, 4.0, 2.0], [1.0, 2.0, 1.0]], dtype=np.float32) / 16.0
    orig_rgb = rgba[:, :, :3].astype(np.float32)
    for _ in range(smooth_passes):
        for c in range(3):
            blurred = convolve(rgb[:, :, c], k, mode="nearest")
            rgb[:, :, c] = np.where(opaque, orig_rgb[:, :, c], blurred)
    return np.clip(np.round(rgb), 0, 255).astype(np.uint8)


def fill_diamond_mirror(rgba_1x: np.ndarray) -> np.ndarray:
    """Fill exterior of a 44x44 isometric diamond by exact 45-degree mirror reflection across
    all 4 diamond borders so neural convs see continuous terrain with ZERO black corners."""
    h, w, _ = rgba_1x.shape
    if h != 44 or w != 44:
        return dilate_rgb_into_transparent(rgba_1x, iters=24)
    rgb = rgba_1x[:, :, :3].copy()
    mask = rgba_1x[:, :, 3] > 0
    if not np.any(mask):
        return rgb
    # Fill any interior 1px color-key black pixels before reflecting
    interior_filled = dilate_rgb_into_transparent(rgba_1x, iters=8)
    out = interior_filled.copy()
    for y in range(44):
        for x in range(44):
            if mask[y, x]:
                continue
            rx, ry = x, y
            for _ in range(4):
                if rx + ry < 21:
                    rx, ry = 21 - ry, 21 - rx
                elif rx + ry > 65:
                    rx, ry = 65 - ry, 65 - rx
                if rx - ry > 22:
                    rx, ry = ry + 22, rx - 22
                elif ry - rx > 22:
                    rx, ry = ry - 22, rx + 22
                rx = max(0, min(43, rx))
                ry = max(0, min(43, ry))
                if mask[ry, rx]:
                    break
            out[y, x] = interior_filled[ry, rx]
    return out


def make_land_diamond_mask(scale: int) -> np.ndarray:
    """Exact seamless isometric diamond alpha mask for 44x44 * scale land tiles."""
    size = 44 * scale
    half = size // 2
    mask = np.zeros((size, size), dtype=np.uint8)
    for y in range(half):
        start = half - (y + 1)
        length = (y + 1) * 2
        mask[y, start : start + length] = 255
    for y in range(half):
        start = y
        length = (half - y) * 2
        mask[y + half, start : start + length] = 255
    return mask


def is_exact_diamond_art(rgba_1x: np.ndarray, dm1: np.ndarray) -> bool:
    """Detect 44x44 static floor/paver/cobble/roof diamond sprites (e.g. 0x0515..0x0524, 0x055c..0x0561)
    so they receive an exact seamless diamond mask matching land/ tiles without soft-alpha halo seams."""
    if rgba_1x.shape[0] != 44 or rgba_1x.shape[1] != 44:
        return False
    a1 = rgba_1x[:, :, 3] > 0
    dm = dm1 > 0
    # Zero pixels outside the diamond, and >= 98% of interior diamond filled (tolerates <= 20 1-bit black holes)
    outside = int(np.sum(a1 & ~dm))
    inside = int(np.sum(a1 & dm))
    return outside == 0 and inside >= 992


def upscale_alpha_crisp(alpha_u8: np.ndarray, target_w: int, target_h: int) -> np.ndarray:
    """Crisp non-bloating silhouette alpha upscale matching UO's binary 1-bit cutout contract.

    CrossUO world passes render opaque sprites with AlphaTestFunc_Greater(0.0) and blending off,
    so ANY semi-transparent fringe (0 < a < 128) bloats silhouettes outward and creates ghosted
    double-edges along roof eaves and sprite cutouts. Thresholding bicubic alpha cleanly at 0.50
    preserves exact 1x area with smooth 4x curved/diagonal silhouettes while keeping zero ghost bloat.
    """
    pil_a = Image.fromarray(alpha_u8, mode="L").resize((target_w, target_h), Image.Resampling.BICUBIC)
    a = np.asarray(pil_a, dtype=np.float32) / 255.0
    return np.where(a >= 0.50, 255, 0).astype(np.uint8)


def is_texmap_periodic(rgb_u8: np.ndarray) -> bool:
    """Distinguish seamless wrap-around terrain texmaps (grass, cobbles, dirt, wood, stone) from
    directional transition texmaps (e.g. grass-to-dirt edge) so wrap-padding never bleeds across seams."""
    f = rgb_u8.astype(np.float32)
    h, w, _ = f.shape
    if h < 8 or w < 8:
        return True
    tb_diff = float(np.abs(f[0, :, :] - f[-1, :, :]).mean())
    lr_diff = float(np.abs(f[:, 0, :] - f[:, -1, :]).mean())
    # Compare opposite-edge jump against typical adjacent-row variance
    adj_diff = float(np.abs(f[1:, :, :] - f[:-1, :, :]).mean() + np.abs(f[:, 1:, :] - f[:, :-1, :]).mean()) * 0.5
    thresh = max(24.0, adj_diff * 2.2)
    return tb_diff <= thresh and lr_diff <= thresh


def match_land_to_texmap(land_1x: np.ndarray, tex_1x: np.ndarray):
    """Determine if a 44x44 land diamond faithfully matches a 45-deg projection of its 64x64/128x128 texmap.
    Returns (matches: bool, best_orient: (swap_uv, flip_u, flip_v))."""
    mask = land_1x[:, :, 3] > 0
    if mask.sum() < 900:
        return False, (False, False, False)
    lf = land_1x[:, :, :3].astype(np.float32)
    ldil = fill_diamond_mirror(land_1x).astype(np.float32)
    l_blur = np.stack([gaussian_filter(ldil[:, :, c], sigma=2.5, mode="nearest") for c in range(3)], axis=-1)
    l_mean = lf[mask].mean(axis=0)
    l_std = float(l_blur[mask].std())

    th, tw, _ = tex_1x.shape
    tf = tex_1x[:, :, :3].astype(np.float32)
    periodic = is_texmap_periodic(tex_1x[:, :, :3])
    bmode = "wrap" if periodic else "nearest"
    t_blur = np.stack([gaussian_filter(tf[:, :, c], sigma=2.5 * (th / 44.0), mode=bmode) for c in range(3)], axis=-1)
    t_mean = tf.mean(axis=(0, 1))
    gain = np.where(t_mean > 1.0, np.clip(l_mean / np.maximum(t_mean, 1.0), 0.65, 1.35), 1.0)
    scalar_gain = float(l_mean.mean() / max(t_mean.mean(), 1.0))
    chroma_err = float(np.abs(l_mean - t_mean * scalar_gain).mean())

    half = 22.0
    yy, xx = np.mgrid[0:44, 0:44].astype(np.float32) + 0.5
    dx = (xx - half) / half
    dy = (yy - half) / half
    u = 0.5 * (dx + dy) + 0.5
    v = 0.5 * (dy - dx) + 0.5

    coord_mode = "wrap" if periodic else "reflect"
    best_mae = 999.0
    best_o = (False, False, False)
    for sw in (False, True):
        for fu in (False, True):
            for fv in (False, True):
                tb = t_blur
                if sw:
                    tb = np.transpose(tb, (1, 0, 2))
                if fu:
                    tb = tb[:, ::-1, :]
                if fv:
                    tb = tb[::-1, :, :]
                tx = u * tw - 0.5
                ty = v * th - 0.5
                if periodic:
                    tx = tx % tw
                    ty = ty % th
                proj = np.empty((44, 44, 3), dtype=np.float32)
                for c in range(3):
                    proj[:, :, c] = map_coordinates(tb[:, :, c], [ty, tx], order=1, mode=coord_mode) * gain[c]
                mae = float(np.abs(proj[mask] - l_blur[mask]).mean())
                if mae < best_mae:
                    best_mae = mae
                    best_o = (sw, fu, fv)

    t_std = float((t_blur * gain[None, None, :]).std())
    matches = (best_mae < 7.5) and (chroma_err < 8.0) and (l_std <= max(t_std * 1.65 + 3.0, 9.0))
    return matches, best_o


def project_texmap_to_land_diamond(
    tex_hd: np.ndarray,
    land_1x: np.ndarray,
    out_size: int,
    orient: tuple,
    periodic: bool,
    diamond_mask: np.ndarray,
) -> np.ndarray:
    """Project an upscaled seamless texmap at 45 degrees into a full out_size x out_size land canvas
    (naturally filling all alpha==0 exterior texels with continuous matched terrain RGB!) and match
    exact 1x per-channel mean brightness so flat land matches sloped texmaps with zero seam."""
    swap_uv, flip_u, flip_v = orient
    t = tex_hd
    if swap_uv:
        t = np.transpose(t, (1, 0, 2))
    if flip_u:
        t = t[:, ::-1, :]
    if flip_v:
        t = t[::-1, :, :]
    th, tw, _ = t.shape
    half = out_size / 2.0
    yy, xx = np.mgrid[0:out_size, 0:out_size].astype(np.float32) + 0.5
    dx = (xx - half) / half
    dy = (yy - half) / half
    u = 0.5 * (dx + dy) + 0.5
    v = 0.5 * (dy - dx) + 0.5
    tx = u * tw - 0.5
    ty = v * th - 0.5
    coord_mode = "wrap" if periodic else "reflect"
    if periodic:
        tx = tx % tw
        ty = ty % th

    proj = np.empty((out_size, out_size, 3), dtype=np.float32)
    for c in range(3):
        proj[:, :, c] = map_coordinates(t[:, :, c].astype(np.float32), [ty, tx], order=3, mode=coord_mode)

    mask1 = land_1x[:, :, 3] > 0
    mask_out = diamond_mask > 0
    for c in range(3):
        src_m = float(land_1x[:, :, c][mask1].mean())
        dst_m = float(proj[:, :, c][mask_out].mean())
        if dst_m > 1.0:
            gain = float(np.clip(src_m / dst_m, 0.72, 1.25))
            proj[:, :, c] *= gain
    return np.clip(np.round(proj), 0, 255).astype(np.uint8)


def bilateral_rgb_1x(rgb_f: np.ndarray, sigma_s: float, sigma_r: float, tile_wrap: bool) -> np.ndarray:
    """Fast edge-preserving 5x5 bilateral filter on float32 [0,1] 1x RGB to suppress 1px pixel-art
    salt-and-pepper dither without blurring real architectural block edges or mortar lines."""
    h, w, _ = rgb_f.shape
    rad = 2
    pad_mode = "wrap" if tile_wrap else "edge"
    padded = np.pad(rgb_f, ((rad, rad), (rad, rad), (0, 0)), mode=pad_mode)
    out = np.zeros_like(rgb_f)
    wsum = np.zeros((h, w, 1), dtype=np.float32)
    inv_2s2 = 1.0 / (2.0 * sigma_s * sigma_s)
    inv_2r2 = 1.0 / (2.0 * sigma_r * sigma_r)
    for dy in range(-rad, rad + 1):
        for dx in range(-rad, rad + 1):
            ws = math.exp(-(dx * dx + dy * dy) * inv_2s2)
            nb = padded[rad + dy : rad + dy + h, rad + dx : rad + dx + w, :]
            diff = nb - rgb_f
            dist2 = (
                0.299 * diff[:, :, 0] * diff[:, :, 0]
                + 0.587 * diff[:, :, 1] * diff[:, :, 1]
                + 0.114 * diff[:, :, 2] * diff[:, :, 2]
                + 0.25 * np.mean(diff * diff, axis=-1)
            )
            wr = np.exp(-dist2 * inv_2r2)
            wt = (ws * wr)[:, :, None]
            out += nb * wt
            wsum += wt
    return out / np.maximum(wsum, 1e-6)


def structure_coherence_1x(rgb_u8: np.ndarray, tile_wrap: bool) -> tuple:
    """Compute 1x Harris/Forstner structure tensor coherence [0,1] and isotropic speckle energy.
    Coherence is high (0.65..1.0) on real edges (brick mortar, shingles, planks, ironwork) and
    low (0.0..0.35) on isotropic 1px dither / speckled stone noise where 4x-UltraSharp hallucinates."""
    mode = "wrap" if tile_wrap else "nearest"
    f = rgb_u8.astype(np.float32) / 255.0
    lum = 0.299 * f[:, :, 0] + 0.587 * f[:, :, 1] + 0.114 * f[:, :, 2]
    kx = np.array([[-1.0, 0.0, 1.0], [-2.0, 0.0, 2.0], [-1.0, 0.0, 1.0]], dtype=np.float32) / 8.0
    ky = kx.T
    gx = convolve(lum, kx, mode=mode)
    gy = convolve(lum, ky, mode=mode)
    jxx = gaussian_filter(gx * gx, sigma=1.35, mode=mode)
    jyy = gaussian_filter(gy * gy, sigma=1.35, mode=mode)
    jxy = gaussian_filter(gx * gy, sigma=1.35, mode=mode)
    trace = jxx + jyy
    det_diff = np.sqrt(np.maximum((jxx - jyy) ** 2 + 4.0 * jxy * jxy, 0.0))
    lam1 = 0.5 * (trace + det_diff)
    lam2 = 0.5 * (trace - det_diff)
    coh = ((lam1 - lam2) / (lam1 + lam2 + 1e-4)) ** 1.5
    smooth_lum = gaussian_filter(lum, sigma=0.85, mode=mode)
    speckle = np.abs(lum - smooth_lum) * (1.0 - coh)
    return coh, speckle


def upscale_rgb_anti_hallucination(
    upscaler: NeuralUpscaler,
    rgb_1x: np.ndarray,
    profile: str,
    tile_wrap: bool,
    opaque_mask_1x=None,
    pad_mode: str = "edge",
) -> tuple:
    """Structure-tensor-guided anti-hallucination 4x upscale.

    Suppresses 1px salt-and-pepper dither BEFORE 4x-UltraSharp strictly on low-coherence noise
    regions (killing Celtic-knot grass, Aztec dirt/cobbles, sheep blobs, and bright cyan/white
    calligraphy lace on speckled granite trims/pavers) while preserving razor-crisp architectural
    edges on bricks, roof shingles, wood planks, windows, and forged iron lampposts.
    Returns (rgb_4x_u8, effective_profile).
    """
    h1, w1, _ = rgb_1x.shape
    h4, w4 = h1 * 4, w1 * 4
    f1 = rgb_1x.astype(np.float32) / 255.0
    coh1, speckle1 = structure_coherence_1x(rgb_1x, tile_wrap=tile_wrap)

    if opaque_mask_1x is not None and np.any(opaque_mask_1x):
        mean_coh = float(coh1[opaque_mask_1x].mean())
        mean_speckle = float(speckle1[opaque_mask_1x].mean())
    else:
        mean_coh = float(coh1.mean())
        mean_speckle = float(speckle1.mean())

    # Auto-promote speckled/dithered stone walls, trims, and blocks (e.g. 0x00dd/0x00de/0x00e6/0x02d8/0x071e)
    # to speckled_stone based on objective 1x coherence & speckle metrics!
    eff_profile = profile
    if profile == "stone_auto":
        if mean_coh < 0.48 or (mean_speckle > 0.015 and mean_coh < 0.54):
            eff_profile = "speckled_stone"
        else:
            eff_profile = "crisp_arch"

    if eff_profile == "organic":
        bilat = bilateral_rgb_1x(f1, sigma_s=1.35, sigma_r=0.20, tile_wrap=tile_wrap)
        clean_w = np.clip(0.88 - 0.55 * coh1, 0.28, 0.88)[:, :, None]
        nn_blend_lo, nn_blend_hi = 0.30, 0.58
        max_resid = 0.075
        clamp_margin = 10.0 / 255.0
    elif eff_profile == "speckled_stone":
        bilat = bilateral_rgb_1x(f1, sigma_s=1.35, sigma_r=0.22, tile_wrap=tile_wrap)
        clean_w = np.clip(0.92 - 0.68 * coh1, 0.16, 0.92)[:, :, None]
        nn_blend_lo, nn_blend_hi = 0.24, 0.74
        max_resid = 0.085
        clamp_margin = 9.0 / 255.0
    elif eff_profile == "foliage":
        bilat = bilateral_rgb_1x(f1, sigma_s=1.15, sigma_r=0.16, tile_wrap=tile_wrap)
        clean_w = np.clip(0.70 - 0.55 * coh1, 0.12, 0.70)[:, :, None]
        nn_blend_lo, nn_blend_hi = 0.45, 0.78
        max_resid = 0.12
        clamp_margin = 13.0 / 255.0
    else:  # "crisp_arch": coherent brick walls, roof shingles, wood, windows, lampposts, props
        bilat = bilateral_rgb_1x(f1, sigma_s=1.00, sigma_r=0.12, tile_wrap=tile_wrap)
        speckle_gate = np.clip((speckle1 - 0.025) / 0.055, 0.0, 1.0)
        clean_w = np.clip(speckle_gate * (1.0 - coh1) * 0.72, 0.0, 0.72)[:, :, None]
        nn_blend_lo, nn_blend_hi = 0.66, 0.95
        max_resid = 0.16
        clamp_margin = 16.0 / 255.0

    pre_f = f1 * (1.0 - clean_w) + bilat * clean_w
    pre_u8 = np.clip(np.round(pre_f * 255.0), 0, 255).astype(np.uint8)

    nn4 = upscaler.upscale_rgb(pre_u8, tile_wrap=tile_wrap, pad=16, pad_mode=pad_mode).astype(np.float32) / 255.0

    mode = "wrap" if tile_wrap else "nearest"
    lo1 = np.stack([minimum_filter(pre_f[:, :, c], size=3, mode=mode) for c in range(3)], axis=-1)
    hi1 = np.stack([maximum_filter(pre_f[:, :, c], size=3, mode=mode) for c in range(3)], axis=-1)
    lo1_u8 = np.clip(np.round(lo1 * 255.0), 0, 255).astype(np.uint8)
    hi1_u8 = np.clip(np.round(hi1 * 255.0), 0, 255).astype(np.uint8)
    coh1_u8 = np.clip(np.round(coh1 * 255.0), 0, 255).astype(np.uint8)

    if tile_wrap:
        p = min(12, h1, w1)

        def up4_wrap(arr_u8, resample, is_gray=False):
            if is_gray:
                padded = np.pad(arr_u8, ((p, p), (p, p)), mode="wrap")
                u = (
                    np.asarray(
                        Image.fromarray(padded, "L").resize(((w1 + 2 * p) * 4, (h1 + 2 * p) * 4), resample),
                        dtype=np.float32,
                    )
                    / 255.0
                )
                return u[p * 4 : p * 4 + h4, p * 4 : p * 4 + w4]
            padded = np.pad(arr_u8, ((p, p), (p, p), (0, 0)), mode="wrap")
            u = (
                np.asarray(
                    Image.fromarray(padded, "RGB").resize(((w1 + 2 * p) * 4, (h1 + 2 * p) * 4), resample),
                    dtype=np.float32,
                )
                / 255.0
            )
            return u[p * 4 : p * 4 + h4, p * 4 : p * 4 + w4, :]

        ref4 = up4_wrap(pre_u8, Image.Resampling.LANCZOS)
        lo4 = up4_wrap(lo1_u8, Image.Resampling.BILINEAR)
        hi4 = up4_wrap(hi1_u8, Image.Resampling.BILINEAR)
        coh4 = up4_wrap(coh1_u8, Image.Resampling.BILINEAR, is_gray=True)
    else:
        ref4 = np.asarray(Image.fromarray(pre_u8, "RGB").resize((w4, h4), Image.Resampling.LANCZOS), dtype=np.float32) / 255.0
        lo4 = np.asarray(Image.fromarray(lo1_u8, "RGB").resize((w4, h4), Image.Resampling.BILINEAR), dtype=np.float32) / 255.0
        hi4 = np.asarray(Image.fromarray(hi1_u8, "RGB").resize((w4, h4), Image.Resampling.BILINEAR), dtype=np.float32) / 255.0
        coh4 = np.asarray(Image.fromarray(coh1_u8, "L").resize((w4, h4), Image.Resampling.BILINEAR), dtype=np.float32) / 255.0

    blend_map = (nn_blend_lo + (nn_blend_hi - nn_blend_lo) * coh4)[:, :, None]
    detail = nn4 - ref4
    detail_soft = max_resid * np.tanh(detail / max(max_resid, 1e-4))
    out4 = ref4 + blend_map * detail_soft
    out4 = np.clip(out4, lo4 - clamp_margin, hi4 + clamp_margin)
    out4 = np.clip(out4, 0.0, 1.0)
    return np.clip(np.round(out4 * 255.0), 0, 255).astype(np.uint8), eff_profile


EMISSIVE_NAME_RE = re.compile(
    r"(torch|brazier|fire|flame|lava|lantern|lamp|candle|candelabra|sconce|moongate|"
    r"hearth|forge|furnace|glow|magic|rune|teleporter|portal|sparkle|light|ember|"
    r"campfire|fireplace|chandel|beacon|crystal)",
    re.IGNORECASE,
)
# Inherently self-luminous non-toggleable effects (fixtures like torches/lamps/candles/fireplaces
# have separate unlit tile IDs without TDF_LIGHTSOURCE and must NOT glow when unlit).
ALWAYS_EMISSIVE_NAME_RE = re.compile(
    r"(lava|moongate|portal|teleporter|sparkle|fire field|energy field|magic field|poison field|paralyze field)",
    re.IGNORECASE,
)
WINDOW_NAME_RE = re.compile(r"\b(window|arrow loop)\b", re.IGNORECASE)
COBBLE_NAME_RE = re.compile(
    r"(cobble|flagstone|paving|tile|curb|step|stair|floor|marble|brick road|stone road)",
    re.IGNORECASE,
)
STONE_NAME_RE = re.compile(
    r"(stone|brick|wall|rock|cliff|cave|granite|slate|shingle|roof|"
    r"pillar|column|statue|arch|castle|tower|fort|plaster|stucco|chimney|hearth|fireplace|oven)",
    re.IGNORECASE,
)
WOOD_NAME_RE = re.compile(
    r"(wood|plank|board|door|table|chair|bench|barrel|chest|crate|fence|sign|post|"
    r"bridge|dock|pier|ship|boat|shelf|bookcase|bed|counter|beam|log|stump|bark|railing|cabinet|desk)",
    re.IGNORECASE,
)
PRECIOUS_METAL_RE = re.compile(
    r"(gold|silver|bronze|copper|brass|armor|plate|sword|blade|shield|candelabra|"
    r"bell|chalice|goblet|crown|jewelry|trophy|compass|spyglass|scales|clock|pentagram|"
    r"alembic|display case|scepter|ring|necklace|bracelet|coin|ingot)",
    re.IGNORECASE,
)
METAL_NAME_RE = re.compile(
    r"(iron|metal|steel|anvil|chain|\bgate\b|grate|lantern|brazier|pot|cauldron|lamp|sconce)",
    re.IGNORECASE,
)
WATER_NAME_RE = re.compile(r"(water|ocean|sea|river|lake|pond|fountain|waterfall|stream|wave)", re.IGNORECASE)
FOLIAGE_NAME_RE = re.compile(
    r"(tree|leaf|leaves|foliage|bush|hedge|fern|vine|flower|plant|cypress|oak|pine|willow|palm|yew|cedar|shrub|ivy)",
    re.IGNORECASE,
)
SOFT_TERRAIN_RE = re.compile(
    r"(grass|meadow|forest|dirt|earth|soil|sand|snow|mud|swamp|marsh|furrow|farm|carpet|rug|cloth|banner|tapestr|curtain|hay|straw)",
    re.IGNORECASE,
)
GLOSS_NAME_RE = re.compile(
    r"(marble|glass|ice|crystal|gem|jewel|potion|bottle|mirror|polished|vial|flask|orb|globe)",
    re.IGNORECASE,
)


def classify_material(kind: str, flags: int, name: str):
    """Return (normal_strength, base_roughness, is_emissive_candidate, emissive_mode, texture_profile, soft_normal)."""
    n = name or ""
    is_wet = bool(flags & TDF_WET) or bool(WATER_NAME_RE.search(n))
    is_wall = bool(flags & TDF_WALL)
    is_roof_flag = bool(flags & TDF_ROOF)
    is_wall_roof = is_wall or is_roof_flag
    is_foliage = bool(flags & TDF_FOLIAGE) or bool(FOLIAGE_NAME_RE.search(n))
    # UO sets TDF_WINDOW + TDF_LIGHTSOURCE on entire plaster/stone wall tiles containing
    # a window cutout so daylight passes through; those wall sprites must NEVER emit glow
    # or take glossy glass roughness across their plaster/stone brickwork.
    is_window = bool(flags & TDF_WINDOW) or bool(WINDOW_NAME_RE.search(n))
    is_light = (not is_window) and (
        bool(flags & TDF_LIGHTSOURCE) or bool(ALWAYS_EMISSIVE_NAME_RE.search(n))
    )
    is_stone_roof = bool(re.search(r"stone roof", n, re.IGNORECASE))
    is_shingle_roof = (is_roof_flag or bool(re.search(r"(shingle|slate|thatch|tile roof|roof)", n, re.IGNORECASE))) and not is_stone_roof
    is_brick = bool(re.search(r"\bbrick", n, re.IGNORECASE))
    is_wood = bool(WOOD_NAME_RE.search(n))
    is_cobble_paver = (
        bool(COBBLE_NAME_RE.search(n))
        and not is_wall_roof
        and not is_wood
        and not bool(GLOSS_NAME_RE.search(n))
    )

    # Calibrated relief strength (avoids harsh etched black grooves while keeping crisp bevels)
    # and physically differentiated PBR roughness (stored in _e alpha channel for hd2d_world.metal).
    if is_wet:
        strength = 0.35
        roughness = 0.20
        profile = "organic"
        soft_normal = True
    elif GLOSS_NAME_RE.search(n) and not is_wall_roof and not is_window:
        strength = 1.70
        roughness = 0.24
        profile = "crisp_arch"
        soft_normal = False
    elif PRECIOUS_METAL_RE.search(n) and not is_wall_roof:
        strength = 2.00
        roughness = 0.32
        profile = "crisp_arch"
        soft_normal = False
    elif METAL_NAME_RE.search(n):
        strength = 1.85
        # Forged/wrought iron (lampposts, braziers, iron fences) needs satin iron roughness
        # ~0.60+ so dark iron shafts read as dark satin metal with restrained sheen, never chrome.
        roughness = 0.64
        profile = "crisp_arch"
        soft_normal = False
    elif is_window:
        strength = 1.90
        roughness = 0.84
        profile = "crisp_arch"
        soft_normal = False
    elif is_stone_roof:
        strength = 1.45
        roughness = 0.80
        profile = "speckled_stone"
        soft_normal = True
    elif is_shingle_roof:
        strength = 1.75
        roughness = 0.80
        profile = "crisp_arch"
        soft_normal = False
    elif is_cobble_paver:
        strength = 1.45 if kind != "texmap" else 1.35
        roughness = 0.76
        profile = "speckled_stone"
        soft_normal = True
    elif SOFT_TERRAIN_RE.search(n):
        strength = 0.85 if kind == "texmap" else 0.90
        roughness = 0.90
        profile = "organic"
        soft_normal = True
    elif is_wood:
        strength = 1.85
        roughness = 0.62
        profile = "crisp_arch"
        soft_normal = False
    elif is_brick:
        strength = 1.95 if kind != "texmap" else 1.50
        roughness = 0.84
        profile = "crisp_arch"
        soft_normal = False
    elif STONE_NAME_RE.search(n) or is_wall_roof:
        strength = 1.90 if kind != "texmap" else 1.50
        roughness = 0.84
        profile = "stone_auto"
        soft_normal = False
    elif is_foliage:
        strength = 1.15
        roughness = 0.88
        profile = "foliage"
        soft_normal = True
    else:
        strength = 1.55 if kind == "art" else 1.00
        roughness = 0.84
        profile = "organic" if kind in ("land", "texmap") else "crisp_arch"
        soft_normal = kind in ("land", "texmap")

    # Emissive classification: strictly real light sources (flames, torches, braziers,
    # lanterns, lamppost flame heads, lit candles, lava, moongates, magic fields).
    # Wall/window tiles ALWAYS have emissive_mode="none" (_e RGB == 0).
    emissive_mode = "none"
    if is_light:
        if re.search(r"(moongate|portal|magic|rune|crystal|sparkle|teleporter|energy)", n, re.IGNORECASE):
            emissive_mode = "magic"
        else:
            emissive_mode = "fire"

    return strength, roughness, (emissive_mode != "none"), emissive_mode, profile, soft_normal


def generate_normal_map(
    rgba: np.ndarray,
    strength: float,
    tile_wrap: bool = False,
    soft_surface: bool = False,
) -> np.ndarray:
    """Multi-scale Scharr tangent-space normal map matching hd2d_world.metal sun coordinates.

    Convention verified against hd2d_world.metal:
      sunL defaults to normalize(-1, -1, 0.5) (light from upper-left -X, -Y).
      Raised ridge left slope has dh/dx > 0 -> normal points left (-X): nx = -gx.
      Raised ridge top slope has dh/dy > 0 -> normal points up (-Y): ny = -gy.
      Every pixel (including transparent pixels) is strictly normalized to unit length.
    """
    rgb = rgba[:, :, :3].astype(np.float32) / 255.0
    alpha = rgba[:, :, 3]
    mode = "wrap" if tile_wrap else "nearest"

    # For transparent sprites, propagate opaque edge RGB across the ENTIRE exterior (via EDT)
    # before multi-scale Gaussian filtering so broad sigmas (radius ~12-16px) NEVER sample black
    # exterior cliffs across roof/wall/flagstone borders.
    if not tile_wrap and np.any(alpha == 0):
        dilated = dilate_rgb_into_transparent(rgba, iters=16).astype(np.float32) / 255.0
        lum = 0.299 * dilated[:, :, 0] + 0.587 * dilated[:, :, 1] + 0.114 * dilated[:, :, 2]
    else:
        lum = 0.299 * rgb[:, :, 0] + 0.587 * rgb[:, :, 1] + 0.114 * rgb[:, :, 2]

    if soft_surface:
        # Smooth organic micro-jitter so grass/dirt/cobbles/pavers never get dark etched trenches
        h_fine = gaussian_filter(lum, sigma=1.45, mode=mode)
        h_med = gaussian_filter(lum, sigma=2.90, mode=mode)
        h_broad = gaussian_filter(lum, sigma=5.40, mode=mode)
        wf, wm, wb = 0.34, 0.42, 0.24
    else:
        # Clean architectural relief: crisp brick mortar, wood planks, and roof shingles without
        # 1px pixel-noise micro-etching
        h_fine = gaussian_filter(lum, sigma=0.95, mode=mode)
        h_med = gaussian_filter(lum, sigma=2.05, mode=mode)
        h_broad = gaussian_filter(lum, sigma=4.20, mode=mode)
        wf, wm, wb = 0.45, 0.38, 0.17

    kx = np.array([[-3.0, 0.0, 3.0], [-10.0, 0.0, 10.0], [-3.0, 0.0, 3.0]], dtype=np.float32) / 32.0
    ky = kx.T

    gx = (
        wf * convolve(h_fine, kx, mode=mode)
        + wm * convolve(h_med, kx, mode=mode)
        + wb * convolve(h_broad, kx, mode=mode)
    )
    gy = (
        wf * convolve(h_fine, ky, mode=mode)
        + wm * convolve(h_med, ky, mode=mode)
        + wb * convolve(h_broad, ky, mode=mode)
    )

    nx = -gx * strength
    ny = -gy * strength
    nz = np.ones_like(nx, dtype=np.float32)
    inv_len = 1.0 / np.sqrt(nx * nx + ny * ny + nz * nz + 1e-8)
    nx *= inv_len
    ny *= inv_len
    nz *= inv_len

    # Clamp strictly to upper hemisphere (nz >= 0.28 prevents crushed-black micro-crevices)
    nz = np.maximum(nz, 0.28)
    inv_len2 = 1.0 / np.sqrt(nx * nx + ny * ny + nz * nz)
    nx *= inv_len2
    ny *= inv_len2
    nz *= inv_len2

    out = np.empty((rgba.shape[0], rgba.shape[1], 4), dtype=np.uint8)
    out[:, :, 0] = np.clip(np.round((nx * 0.5 + 0.5) * 255.0), 0, 255).astype(np.uint8)
    out[:, :, 1] = np.clip(np.round((ny * 0.5 + 0.5) * 255.0), 0, 255).astype(np.uint8)
    out[:, :, 2] = np.clip(np.round((nz * 0.5 + 0.5) * 255.0), 0, 255).astype(np.uint8)
    out[:, :, 3] = 255

    # Neutral unit flat normal (128, 128, 255, 255) on transparent texels
    if not tile_wrap:
        trans = alpha == 0
        out[trans, 0] = 128
        out[trans, 1] = 128
        out[trans, 2] = 255
        out[trans, 3] = 255
    return out


def generate_emissive_roughness_map(rgba: np.ndarray, base_roughness: float, emissive_mode: str) -> np.ndarray:
    """Generate RGBA8 _e texture: RGB = selective emissive glow, A = PBR roughness [0.14..1.0].

    Matches hd2d_world.metal:
      roughness = clamp(emisSample.a, 0.08, 1.0)
      emisClean = max(emisSample.rgb - 0.02, 0.0) / 0.98
    """
    rgb = rgba[:, :, :3].astype(np.float32) / 255.0
    alpha = rgba[:, :, 3]
    opaque = alpha > 16

    lum = 0.299 * rgb[:, :, 0] + 0.587 * rgb[:, :, 1] + 0.114 * rgb[:, :, 2]
    max_c = np.max(rgb, axis=-1)
    min_c = np.min(rgb, axis=-1)
    sat = (max_c - min_c) / np.maximum(max_c, 1e-4)

    # Spatially varying PBR micro-roughness: dark mortar/wood crevices stay matte,
    # raised bevels catch restrained sheen; satin forged iron stays strictly >= 0.60.
    rough = np.clip(base_roughness + (0.48 - lum) * 0.24, 0.14, 0.98)
    rough = np.where(opaque, rough, 1.0)

    emis = np.zeros_like(rgb, dtype=np.float32)

    if emissive_mode == "fire":
        # Warm flames, glowing coals, lantern glass, lava: require genuine warmth (R - B > 0.16)
        # so neutral grey stones, white plaster, and cool iron poles/bases stay strictly 0.0.
        r_minus_b = rgb[:, :, 0] - rgb[:, :, 2]
        warmth = np.clip((r_minus_b - 0.16) / 0.32, 0.0, 1.0)
        warm_flame = np.clip((lum - 0.44) / 0.34, 0.0, 1.0) * warmth
        # White-hot flame core only counts when still warm-tinted or surrounded by warm flame.
        warm_halo = gaussian_filter((warm_flame > 0.25).astype(np.float32), sigma=3.0)
        hot_white = np.clip((lum - 0.84) / 0.16, 0.0, 1.0) * np.clip(
            np.maximum(warmth * 2.0, warm_halo * 2.5), 0.0, 1.0
        )
        flame_score = np.maximum(warm_flame, hot_white * 0.95)
        # Clean noise gate so iron posts/wood handles remain strictly 0.0
        flame_mask = np.where(opaque & (flame_score > 0.14), flame_score, 0.0)
        flame_mask = gaussian_filter(flame_mask, sigma=0.8)
        flame_mask = np.where(opaque & (flame_mask > 0.06), flame_mask, 0.0)
        emis = rgb * flame_mask[:, :, None] * 1.15
    elif emissive_mode == "magic":
        # Moongates, crystals, glowing runes: bright & saturated (any hue)
        magic_score = np.clip((lum - 0.38) / 0.35, 0.0, 1.0) * np.clip((sat - 0.25) / 0.45, 0.0, 1.0)
        hot_core = np.clip((lum - 0.78) / 0.20, 0.0, 1.0)
        mask = np.maximum(magic_score, hot_core)
        mask = np.where(opaque & (mask > 0.14), mask, 0.0)
        mask = gaussian_filter(mask, sigma=0.8)
        mask = np.where(opaque & (mask > 0.06), mask, 0.0)
        emis = rgb * mask[:, :, None] * 1.10

    # Strict <= 0.015 floor clamp -> zero unwanted bloom haze
    emis = np.where(emis > 0.025, np.clip(emis, 0.0, 1.0), 0.0)

    out = np.empty((rgba.shape[0], rgba.shape[1], 4), dtype=np.uint8)
    out[:, :, :3] = np.round(emis * 255.0).astype(np.uint8)
    out[:, :, 3] = np.clip(np.round(rough * 255.0), 22, 255).astype(np.uint8)
    return out


# ---------------------------------------------------------------------------
# End-to-End Asset Processing & Manifest Packaging
# ---------------------------------------------------------------------------
def choose_target_scale(w: int, h: int, requested_scale: int, max_array_dim: int = 512) -> int:
    """Keep physical dims <= 512 so 100% of assets fit in paired _n/_e GPU texture arrays."""
    for s in (requested_scale, 2, 1):
        if s <= requested_scale and w * s <= max_array_dim and h * s <= max_array_dim:
            return s
    return 1


def process_single_asset(
    kind: str,
    asset_id: int,
    rgba_1x: np.ndarray,
    flags: int,
    name: str,
    upscaler: NeuralUpscaler,
    requested_scale: int,
    out_dir: Path,
    resume: bool,
    diamond_cache: dict,
    regen_pbr: bool = False,
    texmap_hd_cache: dict = None,
    extractor: UOArtExtractor = None,
    land_tex_id: int = 0,
):
    h1, w1, _ = rgba_1x.shape
    scale = choose_target_scale(w1, h1, requested_scale, max_array_dim=512)
    tw, th = w1 * scale, h1 * scale

    subdir_map = {"texmap": "texmaps", "land": "land", "art": "art"}
    sub = subdir_map[kind]
    stem = f"0x{asset_id:04x}"
    albedo_rel = f"{sub}/{stem}.png"
    normal_rel = f"{sub}/{stem}_n.png"
    emissive_rel = f"{sub}/{stem}_e.png"

    albedo_path = out_dir / albedo_rel
    normal_path = out_dir / normal_rel
    emissive_path = out_dir / emissive_rel
    albedo_path.parent.mkdir(parents=True, exist_ok=True)

    strength, base_roughness, is_emissive, emissive_mode, profile, soft_normal = classify_material(
        kind, flags, name
    )
    is_texmap = kind == "texmap"

    if 1 not in diamond_cache:
        diamond_cache[1] = make_land_diamond_mask(1)
    is_diamond_art = (kind == "art") and is_exact_diamond_art(rgba_1x, diamond_cache[1])

    if resume and albedo_path.is_file() and normal_path.is_file() and emissive_path.is_file():
        if regen_pbr:
            rgba_existing = np.asarray(Image.open(albedo_path).convert("RGBA"), dtype=np.uint8)
            tex_periodic = is_texmap_periodic(rgba_1x[:, :, :3]) if is_texmap else False
            normal_out = generate_normal_map(
                rgba_existing,
                strength=strength,
                tile_wrap=(is_texmap and tex_periodic),
                soft_surface=soft_normal,
            )
            emissive_out = generate_emissive_roughness_map(
                rgba_existing, base_roughness=base_roughness, emissive_mode=emissive_mode
            )
            Image.fromarray(normal_out, mode="RGBA").save(normal_path, compress_level=6)
            Image.fromarray(emissive_out, mode="RGBA").save(emissive_path, compress_level=6)
        if is_texmap and texmap_hd_cache is not None:
            rgb_existing = np.asarray(Image.open(albedo_path).convert("RGB"), dtype=np.uint8)
            texmap_hd_cache[asset_id] = (rgb_existing, is_texmap_periodic(rgba_1x[:, :, :3]))
        return {
            "kind": kind,
            "id": f"0x{asset_id:04x}",
            "albedo": albedo_rel,
            "normal": normal_rel,
            "emissive": emissive_rel,
            "texScale": scale,
        }, is_emissive, True

    # 1. Anti-hallucination 4x RGB reconstruction
    projected_from_texmap = False
    tex_periodic = is_texmap_periodic(rgba_1x[:, :, :3]) if is_texmap else False
    eff_profile = profile

    if (
        kind == "land"
        and scale > 1
        and land_tex_id != 0
        and texmap_hd_cache is not None
        and land_tex_id in texmap_hd_cache
        and extractor is not None
    ):
        tex_1x = extractor.extract_texmap(land_tex_id)
        if tex_1x is not None:
            matches, orient = match_land_to_texmap(rgba_1x, tex_1x)
            if matches:
                tex_hd, t_periodic = texmap_hd_cache[land_tex_id]
                if scale not in diamond_cache:
                    diamond_cache[scale] = make_land_diamond_mask(scale)
                rgb_out = project_texmap_to_land_diamond(
                    tex_hd, rgba_1x, tw, orient, t_periodic, diamond_cache[scale]
                )
                projected_from_texmap = True
                soft_normal = True

    if not projected_from_texmap:
        if scale > 1:
            if is_texmap:
                rgb_in = rgba_1x[:, :, :3]
                opaque_1x = None
                pad_mode = "edge" if tex_periodic else "reflect"
            elif kind == "land" or is_diamond_art:
                rgb_in = fill_diamond_mirror(rgba_1x)
                opaque_1x = rgba_1x[:, :, 3] > 0
                pad_mode = "reflect"
            else:
                rgb_in = dilate_rgb_into_transparent(rgba_1x, iters=20)
                opaque_1x = rgba_1x[:, :, 3] > 0
                pad_mode = "edge"

            rgb_4x, eff_profile = upscale_rgb_anti_hallucination(
                upscaler,
                rgb_in,
                profile=profile,
                tile_wrap=(is_texmap and tex_periodic),
                opaque_mask_1x=opaque_1x,
                pad_mode=pad_mode,
            )
            if eff_profile == "speckled_stone":
                strength = min(strength, 1.55)
                soft_normal = True

            if scale == 4:
                rgb_out = rgb_4x
            else:
                rgb_out = np.asarray(
                    Image.fromarray(rgb_4x, mode="RGB").resize((tw, th), Image.Resampling.LANCZOS),
                    dtype=np.uint8,
                )
        else:
            rgb_out = rgba_1x[:, :, :3].copy()

    if is_texmap and texmap_hd_cache is not None:
        texmap_hd_cache[asset_id] = (rgb_out, tex_periodic)

    # 2. Crisp non-bloating alpha channel reconstruction
    if is_texmap:
        alpha_out = np.full((th, tw), 255, dtype=np.uint8)
    elif kind == "land" or is_diamond_art:
        if scale not in diamond_cache:
            diamond_cache[scale] = make_land_diamond_mask(scale)
        alpha_out = diamond_cache[scale]
    else:
        if scale == 1:
            alpha_out = rgba_1x[:, :, 3].copy()
        else:
            alpha_out = upscale_alpha_crisp(rgba_1x[:, :, 3], tw, th)

    rgba_out = np.concatenate([rgb_out, alpha_out[:, :, None]], axis=-1)

    # CRITICAL SEAM KILLER: NEVER zero RGB on alpha==0 texels!
    # Hardware bilinear sampling & 4-tap box prefiltering across 45-degree land diamonds,
    # stone pavers, roof eaves, and sprite edges blends opaque texels with adjacent alpha==0
    # texels. Keeping continuous exterior RGB (projected terrain for land, EDT-dilated opaque
    # boundary color for sprites) guarantees ZERO 1px black diamond seams & ZERO dark edge halos!
    if not is_texmap and not projected_from_texmap and np.any(alpha_out == 0):
        bled_rgb = dilate_rgb_into_transparent(rgba_out, iters=12)
        rgba_out = np.concatenate([bled_rgb, alpha_out[:, :, None]], axis=-1)

    # 3. Calibrated tangent-space _n normal map + _e emissive/roughness map
    normal_out = generate_normal_map(
        rgba_out,
        strength=strength,
        tile_wrap=(is_texmap and tex_periodic),
        soft_surface=soft_normal,
    )
    emissive_out = generate_emissive_roughness_map(
        rgba_out, base_roughness=base_roughness, emissive_mode=emissive_mode
    )

    Image.fromarray(rgba_out, mode="RGBA").save(albedo_path, compress_level=6)
    Image.fromarray(normal_out, mode="RGBA").save(normal_path, compress_level=6)
    Image.fromarray(emissive_out, mode="RGBA").save(emissive_path, compress_level=6)

    entry = {
        "kind": kind,
        "id": f"0x{asset_id:04x}",
        "albedo": albedo_rel,
        "normal": normal_rel,
        "emissive": emissive_rel,
        "texScale": scale,
    }
    return entry, is_emissive, False


def collect_legacy_overrides(out_dir: Path, generated_keys: set) -> list:
    """Preserve any existing non-generated 1x overrides (e.g. gumps/51658.png, art/0x7fac.png)."""
    folder_to_kind = {
        "gumps": "gump",
        "art": "art",
        "land": "land",
        "texmaps": "texmap",
        "lights": "light",
    }
    extras = []
    for folder, kind in folder_to_kind.items():
        d = out_dir / folder
        if not d.is_dir():
            continue
        for p in sorted(d.glob("*.png")):
            stem = p.stem
            if stem.endswith("_n") or stem.endswith("_e") or stem.endswith("_orm"):
                continue
            try:
                aid = int(stem, 16) if stem.lower().startswith("0x") else int(stem, 10)
            except ValueError:
                continue
            if (kind, aid) in generated_keys:
                continue
            extras.append(
                {
                    "kind": kind,
                    "id": f"0x{aid:04x}" if stem.lower().startswith("0x") else aid,
                    "albedo": f"{folder}/{p.name}",
                    "texScale": 1,
                }
            )
    return extras


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--data-dir", required=True, help="UO client data directory (read-only)")
    parser.add_argument("--out-dir", required=True, help="Output HD ExternalImages pack directory")
    parser.add_argument("--model", required=True, help="Path to 4x-UltraSharp.pth or RealESRGAN_x4plus.pth")
    parser.add_argument("--scale", type=int, choices=[2, 4], default=4, help="Target upscale factor")
    parser.add_argument(
        "--region",
        choices=["britain", "felucca-core", "custom"],
        default="britain",
        help="Map region to scan for asset prioritization",
    )
    parser.add_argument("--bbox", default="1280,1420,1720,1860", help="Custom x0,y0,x1,y1 when --region=custom")
    parser.add_argument("--max-texmaps", type=int, default=400, help="Max top texmap IDs to process")
    parser.add_argument("--max-land", type=int, default=400, help="Max top land diamond IDs to process")
    parser.add_argument("--max-art", type=int, default=1200, help="Max top static art IDs to process")
    parser.add_argument("--device", default="auto", choices=["auto", "mps", "cpu"])
    parser.add_argument("--resume", action="store_true", help="Skip neural upscale for already-generated albedos")
    parser.add_argument(
        "--regen-pbr",
        action="store_true",
        help="When combined with --resume, re-synthesize _n and _e maps from existing upscaled albedos",
    )
    parser.add_argument("--validate", action="store_true", help="Run hd_pack_validate.py after generation")
    args = parser.parse_args()

    t0 = time.monotonic()
    data_dir = Path(args.data_dir)
    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    print(f"[hd_art_pipeline] Loading UO archives from {data_dir} (read-only)…")
    extractor = UOArtExtractor(data_dir)

    if args.region == "britain":
        # Covers ALL of Britain city, Castle British, Bank, Mage Guild, shops, harbor cliffs, ocean, & nearby woods
        x0, y0, x1, y1 = 1280, 1420, 1720, 1860
        core_box = (1360, 1520, 1640, 1780)
    elif args.region == "felucca-core":
        x0, y0, x1, y1 = 1000, 1000, 2600, 2600
        core_box = (1350, 1500, 1650, 1800)
    else:
        x0, y0, x1, y1 = [int(v) for v in args.bbox.split(",")]
        core_box = None

    print(f"[hd_art_pipeline] Scanning map0/statics0 region ({x0},{y0})..({x1},{y1})…")
    texmap_counts, land_counts, art_counts = scan_region_usage(
        data_dir, extractor, x0, y0, x1, y1, core_box=core_box
    )

    # Always boost LightSource static tiles found in the region so torches/lamps/braziers bloom
    for aid in list(art_counts.keys()):
        if aid < len(extractor.static_meta):
            flags, _h, name = extractor.static_meta[aid]
            if (flags & TDF_LIGHTSOURCE) or EMISSIVE_NAME_RE.search(name):
                art_counts[aid] += 5000

    # Also ensure classic high-visibility Britain light sources (wall torches, streetlamps, candles, braziers, moongate)
    classic_lights = [
        0x09FB, 0x09FC, 0x09FD, 0x09FE,  # wall sconce
        0x0A05, 0x0A06, 0x0A07, 0x0A0A, 0x0A0B, 0x0A0C,  # wall torches
        0x0A15, 0x0A16, 0x0A17, 0x0A26, 0x0A27, 0x0A28,  # lanterns & candles
        0x0B20, 0x0B21, 0x0B22, 0x0B23, 0x0B24, 0x0B25,  # lampposts
        0x0DE3, 0x0E31, 0x0F6C,  # campfire, brazier, blue moongate
        0x19AA, 0x19AB, 0x19BB,  # standing braziers
    ]
    for aid in classic_lights:
        art_counts[aid] += 2000

    top_texmaps = [tid for tid, _ in texmap_counts.most_common(args.max_texmaps)]
    top_lands = [lid for lid, _ in land_counts.most_common(args.max_land)]
    top_arts = [aid for aid, _ in art_counts.most_common(args.max_art)]

    print(
        f"[hd_art_pipeline] Selected candidates: {len(top_texmaps)} texmaps, "
        f"{len(top_lands)} land tiles, {len(top_arts)} static art sprites"
    )

    print(f"[hd_art_pipeline] Loading 4x neural upscaler {args.model}…")
    upscaler = NeuralUpscaler(Path(args.model), device_pref=args.device)
    print(f"[hd_art_pipeline] Inference device: {upscaler.device} (fp16={upscaler.use_fp16})")

    # Build reverse lookup from texmap_id -> representative land (flags, name)
    texmap_meta = {}
    for lid, (flags, tid, name) in enumerate(extractor.land_meta):
        if tid != 0 and tid not in texmap_meta:
            texmap_meta[tid] = (flags, name)

    entries = []
    generated_keys = set()
    diamond_cache = {}
    texmap_hd_cache = {}
    stats = collections.Counter()

    # 1. Texmaps (stretched terrain)
    for idx, tid in enumerate(top_texmaps, 1):
        rgba = extractor.extract_texmap(tid)
        if rgba is None:
            continue
        flags, name = texmap_meta.get(tid, (0, "terrain"))
        entry, is_emis, skipped = process_single_asset(
            "texmap",
            tid,
            rgba,
            flags,
            name,
            upscaler,
            args.scale,
            out_dir,
            args.resume,
            diamond_cache,
            regen_pbr=args.regen_pbr,
            texmap_hd_cache=texmap_hd_cache,
        )
        entries.append(entry)
        generated_keys.add(("texmap", tid))
        stats["texmap"] += 1
        stats[f"scale_{entry['texScale']}x"] += 1
        if is_emis:
            stats["emissive_lit"] += 1
        if skipped:
            stats["resumed"] += 1
        if idx % 50 == 0 or idx == len(top_texmaps):
            print(f"  [texmap] {idx}/{len(top_texmaps)} ({time.monotonic() - t0:.1f}s)")

    # 2. Land diamonds (flat terrain — seamlessly projected from cached 4x texmaps when uniform)
    for idx, lid in enumerate(top_lands, 1):
        rgba = extractor.extract_land(lid)
        if rgba is None:
            continue
        flags, tid, name = extractor.land_meta[lid] if lid < len(extractor.land_meta) else (0, 0, "land")
        entry, is_emis, skipped = process_single_asset(
            "land",
            lid,
            rgba,
            flags,
            name,
            upscaler,
            args.scale,
            out_dir,
            args.resume,
            diamond_cache,
            regen_pbr=args.regen_pbr,
            texmap_hd_cache=texmap_hd_cache,
            extractor=extractor,
            land_tex_id=tid,
        )
        entries.append(entry)
        generated_keys.add(("land", lid))
        stats["land"] += 1
        stats[f"scale_{entry['texScale']}x"] += 1
        if is_emis:
            stats["emissive_lit"] += 1
        if skipped:
            stats["resumed"] += 1
        if idx % 50 == 0 or idx == len(top_lands):
            print(f"  [land]   {idx}/{len(top_lands)} ({time.monotonic() - t0:.1f}s)")

    # 3. Static art (walls, roofs, floors, trees, props, torches, furniture, cliffs)
    for idx, aid in enumerate(top_arts, 1):
        rgba = extractor.extract_static(aid)
        if rgba is None:
            continue
        flags, _h, name = extractor.static_meta[aid] if aid < len(extractor.static_meta) else (0, 0, "static")
        entry, is_emis, skipped = process_single_asset(
            "art",
            aid,
            rgba,
            flags,
            name,
            upscaler,
            args.scale,
            out_dir,
            args.resume,
            diamond_cache,
            regen_pbr=args.regen_pbr,
        )
        entries.append(entry)
        generated_keys.add(("art", aid))
        stats["art"] += 1
        stats[f"scale_{entry['texScale']}x"] += 1
        if is_emis:
            stats["emissive_lit"] += 1
        if skipped:
            stats["resumed"] += 1
        if idx % 50 == 0 or idx == len(top_arts):
            print(f"  [art]    {idx}/{len(top_arts)} ({time.monotonic() - t0:.1f}s)")

    # Preserve existing non-generated overrides (e.g. gumps/51658.png, art/0x7fac.png)
    legacy_entries = collect_legacy_overrides(out_dir, generated_keys)
    entries.extend(legacy_entries)

    manifest = {
        "schemaVersion": 1,
        "packId": f"britannia-hd2d-{args.region}-{args.scale}x-pbr",
        "format": "png32",
        "defaultTexScale": args.scale,
        "entries": entries,
    }
    manifest_path = out_dir / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    elapsed = time.monotonic() - t0
    print(
        f"[hd_art_pipeline] DONE in {elapsed:.1f}s: "
        f"texmaps={stats['texmap']}, land={stats['land']}, art={stats['art']} "
        f"(+ {len(legacy_entries)} preserved overrides), "
        f"4x={stats['scale_4x']}, 2x={stats['scale_2x']}, 1x={stats['scale_1x']}, "
        f"emissive_candidates={stats['emissive_lit']}, total_entries={len(entries)}"
    )
    print(f"[hd_art_pipeline] Wrote {manifest_path}")

    if args.validate:
        validator = Path(__file__).resolve().parent / "hd_pack_validate.py"
        print(f"[hd_art_pipeline] Running validator {validator}…")
        res = subprocess.run(
            [sys.executable, str(validator), str(out_dir)],
            check=False,
        )
        if res.returncode != 0:
            sys.exit(res.returncode)


if __name__ == "__main__":
    main()
