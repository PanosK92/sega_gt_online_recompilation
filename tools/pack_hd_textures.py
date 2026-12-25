"""Pack generated PBR PNG texture sets (albedo, normal, roughness, metalness)
and curated HD UI PNGs into pre-mipped DX10 .dds files (BC7/BC5 compressed by default)
+ index.txt for runtime loading in binaries/textures/, with optional --zip release packaging.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import io
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import urllib.request
import zipfile
from pathlib import Path
import numpy as np
from PIL import Image


DXGI_FORMAT_R8G8B8A8_UNORM = 28
DXGI_FORMAT_R8G8_UNORM = 49
DXGI_FORMAT_BC5_UNORM = 83
DXGI_FORMAT_BC7_UNORM = 98

TEXCONV_URL = "https://github.com/microsoft/DirectXTex/releases/download/may2026/texconv.exe"

# Mapping from starter base stem -> (afs archive path in ISO, original DDS filename)
STARTER_SOURCES = {
    "01_showroom_floor_main__07200004": ("afs/show.afs", "showroom2_jimen.dds"),
    "02_showroom_floor_outer__07200005": ("afs/show.afs", "showroom2_jimen2.dds"),
    "03_showroom_wall__07200006": ("afs/show.afs", "showroom2_kabe.dds"),
    "04_road_asphalt_circuit__02500041": ("afs/course10.afs", "c10_romen02_M.dds"),
    "05_road_asphalt_oval__0840003f": ("afs/course01.afs", "ame_romen_j0_M.dds"),
    "06_road_asphalt_city__01f000e4": ("afs/course04.afs", "road_01_M.dds"),
    "07_track_curb_zebra__027000f7": ("afs/course12.afs", "tdc_zebra0_M.dds"),
    "08_track_grass__08400073": ("afs/course02.afs", "c02_ovl_allshiba1_M.dds"),
    "09_car_tire_shared22__00300010": ("afs/mer_190e.afs", "190e_tire.dds"),
    "10_car_tire_shared12__0480001c": ("afs/hon_civic01.afs", "tireptn01a.dds"),
}

# Exact-art cross-course / cross-car mip0 hash aliases (primary_hash -> [alias_hashes]).
# One packed HD PBR DDS set automatically upgrades all listed hashes in index.txt.
PBR_HASH_ALIASES: dict[str, list[str]] = {
    "4d9139e1845e92fc": ["77ff1633d793764e"],  # tdc_zebra0_m: course12/12r -> course10/10r/11/11r
    "a9a5746e8521e441": ["a9efe36a831d7cb9"],  # 190e_tire (23 cars) -> gtr_tire (9 more cars = 32 cars)
    "03323506e7dcb929": ["a0669c3c6c80f4b5"],  # road_04_m: course04-06r -> course06
    "dd201a8ebd171536": ["1048dc79af3bd279"],  # hodou_top01_m: course06/06r -> course04/04r/05
    "94451f3c219a2767": ["0a7dcb8042b3be56"],  # nur_romen00_m: course18 -> course07
    "282ca9ded6af42f1": ["5f6d9569f6337e45"],  # nur_romen01_m: course08 -> course09/09r
    "75f73db9bcabc7ee": ["e1e59b1e8f0fdddf"],  # c14r_romen00_m: course14/15 -> course14r/15r
    "ca2e29a838222246": ["c3519646a0a948b5"],  # cs16_rd03a_m: course16 -> course16r
    "65befac1db23bbba": ["f5872cdfc21bc3aa"],  # cs16_rd05a_m: course16 -> course16r
    "2f1d46e96716f9bc": ["50a43039cd49fffa"],  # c10_rokata07_m: course10/11 -> course12/12r
    "83f62a1650509614": ["95c9a256a5cba13e"],  # c08_dote10_m: course08/18 -> course07/07r
    "0410bce917c5b9f2": ["569222d58f6c4837"],  # c08_siba12_m: course08/18 -> course07/07r
    "fe49e1fe4d4c4d74": ["ff26d1dd2d08fa4e"],  # cs16_rdsd03a_m: course16 -> course16r
}


def fnv64(data: bytes) -> int:
    h = 0xCBF29CE484222325
    for b in data:
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def read_iso_mip0_hashes(iso_path: Path) -> dict[str, int]:
    f = iso_path.open("rb")
    xiso_base = None
    for off in (0, 0x18300000, 0xFD90000):
        f.seek(off + 32 * 2048)
        if f.read(20) == b"MICROSOFT*XBOX*MEDIA":
            xiso_base = off
            break
    if xiso_base is None:
        raise RuntimeError(f"Not a valid Xbox ISO: {iso_path}")
    root_sec, root_sz = struct.unpack("<II", f.read(8))
    files: dict[str, tuple[int, int]] = {}

    def walk(sec: int, sz: int, prefix: str = "") -> None:
        f.seek(xiso_base + sec * 2048)
        buf = f.read(sz)
        seen = set()

        def visit(o: int) -> None:
            if o in seen or o + 14 > len(buf):
                return
            seen.add(o)
            left, right, fsec, fsz, attr, nlen = struct.unpack_from("<HHIIBB", buf, o)
            name = buf[o + 14 : o + 14 + nlen].decode("ascii", "replace")
            path = f"{prefix}/{name}" if prefix else name
            if attr & 0x10:
                if fsec and fsz:
                    walk(fsec, fsz, path)
            else:
                files[path.lower()] = (fsec, fsz)
            if left and left != 0xFFFF:
                visit(left * 4)
            if right and right != 0xFFFF:
                visit(right * 4)

        visit(0)

    walk(root_sec, root_sz)

    by_afs: dict[str, list[tuple[str, str]]] = {}
    for stem, (afs_rel, dds_name) in STARTER_SOURCES.items():
        by_afs.setdefault(afs_rel.lower(), []).append((stem, dds_name.lower()))

    hashes: dict[str, int] = {}
    for afs_rel, wanted in by_afs.items():
        sec, sz = files[afs_rel]
        f.seek(xiso_base + sec * 2048)
        afs = f.read(sz)
        cnt = struct.unpack_from("<I", afs, 4)[0]
        want_map = {dds_name: stem for stem, dds_name in wanted}
        for i in range(cnt):
            eoff, esz = struct.unpack_from("<II", afs, 8 + i * 8)
            if afs[eoff : eoff + 4] != b"PK\x03\x04":
                continue
            with zipfile.ZipFile(io.BytesIO(afs[eoff : eoff + esz])) as zf:
                for info in zf.infolist():
                    bn = Path(info.filename).name.lower()
                    if bn in want_map:
                        raw = zf.read(info)
                        h, w = struct.unpack_from("<II", raw, 12)
                        fourcc = raw[84:88]
                        bpp = struct.unpack_from("<I", raw, 88)[0]
                        if fourcc == b"DXT1":
                            mip0_sz = ((w + 3) // 4) * ((h + 3) // 4) * 8
                        elif fourcc in (b"DXT3", b"DXT5"):
                            mip0_sz = ((w + 3) // 4) * ((h + 3) // 4) * 16
                        else:
                            mip0_sz = w * h * (bpp // 8)
                        hashes[want_map[bn]] = fnv64(raw[128 : 128 + mip0_sz])
    f.close()
    return hashes


def write_dds_dx10(path: Path, width: int, height: int, dxgi_format: int, bpp_bytes: int, mips: list[bytes]) -> None:
    dds_flags = 0x1 | 0x2 | 0x4 | 0x8 | 0x1000 | 0x20000  # CAPS|HEIGHT|WIDTH|PITCH|PIXELFORMAT|MIPMAPCOUNT
    dds_caps = 0x1000 | 0x8 | 0x400000  # TEXTURE|COMPLEX|MIPMAP
    pitch = width * bpp_bytes
    header = struct.pack(
        "<4s7I11I",
        b"DDS ",
        124,
        dds_flags,
        height,
        width,
        pitch,
        0,
        len(mips),
        *([0] * 11),
    )
    pixel_format = struct.pack("<2I4s5I", 32, 0x4, b"DX10", 0, 0, 0, 0, 0)
    caps = struct.pack("<5I", dds_caps, 0, 0, 0, 0)
    dx10 = struct.pack("<5I", dxgi_format, 3, 0, 1, 0)  # D3D10_RESOURCE_DIMENSION_TEXTURE2D
    with path.open("wb") as out:
        out.write(header)
        out.write(pixel_format)
        out.write(caps)
        out.write(dx10)
        for mip in mips:
            out.write(mip)


def srgb_to_linear(x: np.ndarray) -> np.ndarray:
    return np.where(x <= 0.04045, x / 12.92, ((x + 0.055) / 1.055) ** 2.4)


def linear_to_srgb(x: np.ndarray) -> np.ndarray:
    x = np.clip(x, 0.0, 1.0)
    return np.where(x <= 0.0031308, x * 12.92, 1.055 * (x ** (1.0 / 2.4)) - 0.055)


def downsample_box2x(arr: np.ndarray) -> np.ndarray:
    h, w, c = arr.shape
    nh, nw = max(1, h // 2), max(1, w // 2)
    if nh * 2 == h and nw * 2 == w:
        return arr.reshape(nh, 2, nw, 2, c).mean(axis=(1, 3))
    if nh * 2 == h:
        return arr.reshape(nh, 2, nw, 1, c).mean(axis=(1, 3))
    return arr.reshape(nh, 1, nw, 2, c).mean(axis=(1, 3))


def compute_target_dims(w: int, h: int, max_dim: int) -> tuple[int, int]:
    if max_dim <= 0 or max(w, h) <= max_dim:
        return w, h
    scale = max_dim / float(max(w, h))
    tw = max(4, (int(round(w * scale)) // 4) * 4)
    th = max(4, (int(round(h * scale)) // 4) * 4)
    return tw, th


def pack_albedo_image(im: Image.Image, dst_dds: Path, max_dim: int = 0, *, separate_alpha: bool = False) -> tuple[int, int, int]:
    im = im.convert("RGBA")
    tw, th = compute_target_dims(im.width, im.height, max_dim)
    if (tw, th) != im.size:
        # Xbox materials can read RGB even where alpha is zero (Buffalo Hill runoff).
        # Pillow premultiplies RGBA when resizing, which erases that colour.
        if separate_alpha:
            im = Image.merge("RGBA", [band.resize((tw, th), Image.Resampling.LANCZOS) for band in im.split()])
        else:
            im = im.resize((tw, th), Image.Resampling.LANCZOS)
    arr = np.asarray(im, dtype=np.float32) / 255.0
    h, w, _ = arr.shape
    lin = np.empty_like(arr)
    lin[..., :3] = srgb_to_linear(arr[..., :3])
    lin[..., 3] = arr[..., 3]

    mips: list[bytes] = []
    cur = lin
    while True:
        out = np.empty_like(cur)
        out[..., :3] = linear_to_srgb(cur[..., :3])
        out[..., 3] = np.clip(cur[..., 3], 0.0, 1.0)
        mips.append(np.clip(np.rint(out * 255.0), 0, 255).astype(np.uint8).tobytes())
        if cur.shape[0] == 1 and cur.shape[1] == 1:
            break
        cur = downsample_box2x(cur)

    write_dds_dx10(dst_dds, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 4, mips)
    return w, h, len(mips)


def pack_albedo(src_png: Path, dst_dds: Path, max_dim: int = 0) -> tuple[int, int, int]:
    with Image.open(src_png) as im:
        return pack_albedo_image(im, dst_dds, max_dim=max_dim, separate_alpha=True)


# Stitched 640x480 upright title screen backgrounds -> 4 Xbox tiles (each flipped vertically back to Xbox UV layout).
# Layout on screen (640x512 with 32px black bottom padding):
#   tile 01 (128x256): x=[0..128],   y=[0..256]
#   tile 02 (512x256): x=[128..640], y=[0..256]
#   tile 03 (128x256): x=[0..128],   y=[256..512]
#   tile 04 (512x256): x=[128..640], y=[256..512]
STITCHED_TITLE_BACKGROUNDS = {
    "title_background_widescreen_640x480": [
        ("spr_titleback01X8_uw", "a39bcf70877b0a3f", (0, 0, 128, 256)),
        ("spr_titleback02X8_uw", "b67a5cc7a1b1ce15", (128, 0, 640, 256)),
        ("spr_titleback03X8_uw", "7f505a80cdd8622a", (0, 256, 128, 512)),
        ("spr_titleback04X8_uw", "41d4a98e95d430f9", (128, 256, 640, 512)),
    ],
    "title_background_widescreen_2560x1920": [
        ("spr_titleback01X8_uw", "a39bcf70877b0a3f", (0, 0, 128, 256)),
        ("spr_titleback02X8_uw", "b67a5cc7a1b1ce15", (128, 0, 640, 256)),
        ("spr_titleback03X8_uw", "7f505a80cdd8622a", (0, 256, 128, 512)),
        ("spr_titleback04X8_uw", "41d4a98e95d430f9", (128, 256, 640, 512)),
    ],
    "title_background_widescreen": [
        ("spr_titleback01X8_uw", "a39bcf70877b0a3f", (0, 0, 128, 256)),
        ("spr_titleback02X8_uw", "b67a5cc7a1b1ce15", (128, 0, 640, 256)),
        ("spr_titleback03X8_uw", "7f505a80cdd8622a", (0, 256, 128, 512)),
        ("spr_titleback04X8_uw", "41d4a98e95d430f9", (128, 256, 640, 512)),
    ],
    "title_background_4x3_640x480": [
        ("spr_titleback01X8_u", "78087186275add6a", (0, 0, 128, 256)),
        ("spr_titleback02X8_u", "63463f20ae868eb7", (128, 0, 640, 256)),
        ("spr_titleback03X8_u", "dd0d2b0eab9aa296", (0, 256, 128, 512)),
        ("spr_titleback04X8_u", "2ba6f56e35a629fb", (128, 256, 640, 512)),
    ],
    "career_hub_background_640x480": [
        ("new_segt_back1", "db80ff7d3ddfc3ee", (0, 0, 128, 256)),
        ("new_segt_back2", "b01abfbd724214b2", (128, 0, 640, 256)),
        ("new_segt_back3", "4325e4b203e85bf6", (0, 256, 128, 512)),
        ("new_segt_back4", "daebd1288469ea8f", (128, 256, 640, 512)),
    ],
    "career_hub_background": [
        ("new_segt_back1", "db80ff7d3ddfc3ee", (0, 0, 128, 256)),
        ("new_segt_back2", "b01abfbd724214b2", (128, 0, 640, 256)),
        ("new_segt_back3", "4325e4b203e85bf6", (0, 256, 128, 512)),
        ("new_segt_back4", "daebd1288469ea8f", (128, 256, 640, 512)),
    ],
    "quick_battle_background_640x480": [
        ("new_qui_back1", "73199a3d1e9010a7", (0, 0, 128, 256)),
        ("new_qui_back2", "fb5dfe5b2b0b6122", (128, 0, 640, 256)),
        ("new_qui_back3", "21edbfbe6c5ccee3", (0, 256, 128, 512)),
        ("new_qui_back4", "25ef634ddc89041e", (128, 256, 640, 512)),
    ],
    "quick_battle_background": [
        ("new_qui_back1", "73199a3d1e9010a7", (0, 0, 128, 256)),
        ("new_qui_back2", "fb5dfe5b2b0b6122", (128, 0, 640, 256)),
        ("new_qui_back3", "21edbfbe6c5ccee3", (0, 256, 128, 512)),
        ("new_qui_back4", "25ef634ddc89041e", (128, 256, 640, 512)),
    ],
}


def pack_normal(src_png: Path, dst_dds: Path, max_dim: int = 0) -> tuple[int, int, int]:
    im = Image.open(src_png).convert("RGB")
    tw, th = compute_target_dims(im.width, im.height, max_dim)
    if (tw, th) != im.size:
        im = im.resize((tw, th), Image.Resampling.LANCZOS)
    arr = np.asarray(im, dtype=np.float32) / 255.0 * 2.0 - 1.0
    h, w, _ = arr.shape
    # Ensure unit-length tangent normals at mip 0
    lens = np.maximum(np.linalg.norm(arr, axis=-1, keepdims=True), 1e-6)
    cur = arr / lens

    mips: list[bytes] = []
    while True:
        xy = np.clip(np.rint((cur[..., :2] * 0.5 + 0.5) * 255.0), 0, 255).astype(np.uint8)
        mips.append(xy.tobytes())
        if cur.shape[0] == 1 and cur.shape[1] == 1:
            break
        cur = downsample_box2x(cur)
        lens = np.maximum(np.linalg.norm(cur, axis=-1, keepdims=True), 1e-6)
        cur = cur / lens

    write_dds_dx10(dst_dds, w, h, DXGI_FORMAT_R8G8_UNORM, 2, mips)
    return w, h, len(mips)


def pack_orm(rough_png: Path, metal_png: Path, normal_png: Path, dst_dds: Path, max_dim: int = 2048) -> tuple[int, int, int]:
    r_im = Image.open(rough_png).convert("L")
    m_im = Image.open(metal_png).convert("L")
    n_im = Image.open(normal_png).convert("RGB")

    w, h = r_im.size
    tw, th = compute_target_dims(w, h, max_dim)
    if (tw, th) != (w, h):
        r_im = r_im.resize((tw, th), Image.Resampling.BOX)
        m_im = m_im.resize((tw, th), Image.Resampling.BOX)
        n_im = n_im.resize((tw, th), Image.Resampling.BOX)

    rough = np.asarray(r_im, dtype=np.float32) / 255.0
    metal = np.asarray(m_im, dtype=np.float32) / 255.0
    nrm = np.asarray(n_im, dtype=np.float32) / 255.0 * 2.0 - 1.0
    nrm /= np.maximum(np.linalg.norm(nrm, axis=-1, keepdims=True), 1e-6)

    # Filter roughness in alpha^2 space + Toksvig normal variance so distant surfaces stay realistic
    alpha2 = np.clip(rough, 0.04, 1.0) ** 4
    cur = np.stack([np.ones_like(rough), alpha2, metal, np.ones_like(rough)], axis=-1)
    cur_n = nrm

    mips: list[bytes] = []
    mip_idx = 0
    while True:
        n_len = np.clip(np.linalg.norm(cur_n, axis=-1), 0.1, 1.0)
        toksvig_var = np.clip((1.0 - n_len) / np.maximum(n_len, 0.1), 0.0, 0.5) if mip_idx > 0 else 0.0
        eff_rough = np.clip((cur[..., 1] + toksvig_var) ** 0.25, 0.04, 1.0)
        rgba = np.stack([cur[..., 0], eff_rough, np.clip(cur[..., 2], 0.0, 1.0), np.ones_like(eff_rough)], axis=-1)
        mips.append(np.clip(np.rint(rgba * 255.0), 0, 255).astype(np.uint8).tobytes())
        if cur.shape[0] == 1 and cur.shape[1] == 1:
            break
        cur = downsample_box2x(cur)
        cur_n = downsample_box2x(cur_n)
        mip_idx += 1

    write_dds_dx10(dst_dds, tw, th, DXGI_FORMAT_R8G8B8A8_UNORM, 4, mips)
    return tw, th, len(mips)


def read_dds_meta(path: Path) -> tuple[int, int, int]:
    if not path.is_file() or path.stat().st_size < 148:
        return (0, 0, 0)
    with path.open("rb") as f:
        hdr = f.read(148)
    if hdr[:4] != b"DDS " or hdr[84:88] != b"DX10":
        return (0, 0, 0)
    h, w = struct.unpack_from("<II", hdr, 12)
    dxgi = struct.unpack_from("<I", hdr, 128)[0]
    return (dxgi, w, h)


def read_dds_dxgi_format(path: Path) -> int:
    return read_dds_meta(path)[0]


def ensure_texconv(root: Path) -> Path | None:
    on_path = shutil.which("texconv") or shutil.which("texconv.exe")
    if on_path:
        return Path(on_path)
    local_bin = root / "source" / ".local" / "tools" / "texconv.exe"
    if local_bin.is_file() and local_bin.stat().st_size > 100_000:
        return local_bin
    if sys.platform != "win32":
        return None
    local_bin.parent.mkdir(parents=True, exist_ok=True)
    tmp = local_bin.with_suffix(".exe.tmp")
    print(f"Downloading DirectXTex texconv.exe -> {local_bin} ...")
    req = urllib.request.Request(TEXCONV_URL, headers={"User-Agent": "sega-gt-online-packer"})
    with urllib.request.urlopen(req, timeout=60) as resp, tmp.open("wb") as out:
        shutil.copyfileobj(resp, out)
    tmp.replace(local_bin)
    return local_bin


def compress_dds_bc(dst_dds: Path, bc_format: str, texconv: Path | None) -> None:
    if texconv is None:
        return
    with dst_dds.open("rb") as f:
        hdr = f.read(32)
    h, w = struct.unpack_from("<II", hdr, 12)
    if (w % 4) != 0 or (h % 4) != 0:
        return
    base_cmd = [
        str(texconv),
        "-nologo",
        "-y",
        "-dx10",
        "-f",
        bc_format,
        "-o",
        str(dst_dds.parent),
    ]
    # Try GPU DirectCompute BC7 encoding first (much faster), fall back to CPU automatically.
    cmds = [base_cmd + ["-gpu", "0", str(dst_dds)], base_cmd + [str(dst_dds)]] if bc_format == "BC7_UNORM" else [base_cmd + [str(dst_dds)]]
    for cmd in cmds:
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode == 0:
            return
    raise RuntimeError(f"texconv failed for {dst_dds.name} ({bc_format}): {res.stdout} {res.stderr}")


def needs_repack(
    dst: Path,
    *srcs: Path,
    force: bool = False,
    expected_dxgi: int = 0,
    expected_dims: tuple[int, int] | None = None,
) -> bool:
    if force or not dst.is_file():
        return True
    dxgi, dw, dh = read_dds_meta(dst)
    if expected_dxgi and dxgi != expected_dxgi:
        return True
    if expected_dims and (dw, dh) != expected_dims:
        return True
    dst_mtime = dst.stat().st_mtime
    return any(s.stat().st_mtime > dst_mtime for s in srcs if s.is_file())


CURATED_ROAD_CORE = re.compile(
    r"(romen|road|asph|doro|douro|tarmac|pave|rd\d|rd_|_rd\b|pitlane|pit_?road|start|goal|grid|oudan|crosswalk)",
    re.I,
)
CURATED_CURB = re.compile(r"(zebra|enseki|curb|kerb)", re.I)
CURATED_ROAD_DETAIL = re.compile(
    r"(tiremark|trmk|wadachi|line\d|white_?line|rokata|rdsd|hodou|sidewalk|runoff|roka)",
    re.I,
)
CURATED_GROUND = re.compile(
    r"(siba|shiba|grass|kusa|turf|lawn|gravel|jari|sand|suna|dirt|tuti|tsuchi|soil|mud|snow|snw|yuki|ice|jimen|ground|dote|hara|oka\d|gake|iwa\d|tonnel|tunnnel|tire_barrier|kussyon|sponji)",
    re.I,
)
CURATED_COURSE_EXCL = re.compile(
    r"(kyaku|bill|biru|kanban|kanb|sign|tree|mori|ki_|_ki|stand|tent|kaidan|hasira|tesuri|fence|gard|guard|post|lamp|light|lump|cloud|sora|sky|sun|flag|tower|roof|yane|mado|win|house|shop|arch|gate|bord|board|bara|bar0|bar1|kage|shadow|ura|box|car|truck|bus|ship|boat|plane|heli|crane|tank|drum|cone|pylon|pole|wire|rope|cable|pipe|duct|vent|stair|door|shutter|wall|kabe|pillar|railing|low_tree|sakumoto|hayashi)",
    re.I,
)
CURATED_GARAGE_ARCH = re.compile(
    r"(jimen|yuka|floor|kabe|wall|tenjou|roof|yane|siba|shiba|grass|road|douro|michi|door|shutter|gate|hashira|pillar|concrete|brick|wood|tile|mado|window)",
    re.I,
)
CURATED_CAR_SHARED = re.compile(r"(tire|tyre|b_disk|disk|brake|br_disc|cariper|caliper)", re.I)

CURATED_UI_GROUPS = {
    "pic_spr_title_euro", "pic_spr_title_euro_wide", "pic_spr_title00", "pic_spr_startmenu", "pic_spr_openinglogo",
    "pic_spr_mainmenu", "pic_spr_menucommon", "pic_spr_menucommon_e", "pic_spr_menucommon_f", "pic_spr_menucommon_g",
    "pic_spr_menucommon_i", "pic_spr_menucommon_s", "pic_spr_common", "pic_spr_load", "pic_spr_save", "pic_spr_memory",
    "pic_spr_option", "pic_spr_config", "pic_spr_pause", "pic_spr_meter", "pic_spr_racecommon", "pic_spr_game",
    "pic_spr_game01", "pic_spr_game02", "pic_spr_game03", "pic_spr_navi", "pic_spr_segagt01", "pic_spr_mygarage01",
    "pic_spr_garage", "pic_spr_carshop", "pic_spr_maker", "pic_spr_carselect", "pic_spr_carlogo", "pic_spr_carstatus",
    "pic_syamei", "pic_spr_parts01", "pic_spr_courseselect", "pic_spr_courselogo", "pic_spr_official01",
    "pic_spr_officialrace", "pic_spr_eventrace01", "pic_spr_licenserace", "pic_spr_licenserace_e",
    "pic_spr_licenserace_f", "pic_spr_licenserace_g", "pic_spr_licenserace_i", "pic_spr_licenserace_s",
    "pic_spr_quickbattle", "pic_spr_singlerace", "pic_spr_timeattack", "pic_spr_chronicle01", "pic_spr_chroniclerace",
    "pic_spr_replay", "pic_spr_prize", "pic_spr_testrun",
}


def classify_curated_pbr(
    stem: str,
    hex_h: str,
    src_dir: Path,
    pbr_root: Path,
    manifest_by_hash: dict[str, dict],
) -> tuple[str, tuple[int, int, int]] | None:
    """Return (bucket_name, (alb_max, nrm_max, orm_max)) if selected for the curated pack, else None."""
    if src_dir == pbr_root:
        return ("hero_root", (2048, 1024, 512))
    it = manifest_by_hash.get(hex_h)
    if it is None or it.get("status") == "skip_stub":
        return None
    name = stem.split("__")[0]
    cat = it.get("category", "")
    srcs = " ".join(it.get("sources", [])).lower()
    max_orig = max(int(it.get("width", 0)), int(it.get("height", 0)))
    if cat == "courses":
        if CURATED_COURSE_EXCL.search(name):
            return None
        if CURATED_CURB.search(name):
            return ("course_curb", (1024, 512, 256))
        if CURATED_ROAD_CORE.search(name):
            if max_orig >= 256:
                return ("course_road_main", (2048, 1024, 512))
            return ("course_road_sub", (1024, 512, 256))
        if CURATED_ROAD_DETAIL.search(name):
            return ("course_shoulder_mark", (1024, 512, 256))
        if CURATED_GROUND.search(name) and (it.get("tileable_hint") or max_orig >= 128):
            return ("course_ground", (1024, 512, 256))
        return None
    if cat == "showroom_garage":
        if "show.afs" in srcs:
            return ("showroom", (2048, 1024, 512))
        if "garage_01a.afs" in srcs and CURATED_GARAGE_ARCH.search(name) and max_orig >= 128:
            return ("garage_arch", (1024, 512, 256))
        return None
    if cat == "cars":
        if CURATED_CAR_SHARED.search(name) and int(it.get("occurrence_count", 0)) >= 3:
            return ("car_tires_brakes", (1024, 512, 256))
        return None
    return None


def write_release_zip(out_dir: Path, zip_path: Path, indexed_stems: list[str]) -> int:
    zip_path.parent.mkdir(parents=True, exist_ok=True)
    readme_text = (
        "Sega GT Online — Optional Curated HD Texture Pack\n"
        "=================================================\n\n"
        "Install:\n"
        "  Extract the 'textures' folder next to sega_gt_online_windows.exe\n"
        "  (or sega_gt_online_linux), then open the launcher.\n"
        "  Graphics -> HD textures will automatically enable and show the installed count.\n"
        "  Press Ctrl+G anytime in-game to compare against the original textures live.\n"
    )
    count = 0
    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        zf.writestr("textures/README.txt", readme_text)
        zf.write(out_dir / "index.txt", "textures/index.txt")
        for stem in indexed_stems:
            for suffix in ("_albedo.dds", "_normal.dds", "_orm.dds"):
                p = out_dir / f"{stem}{suffix}"
                if p.is_file():
                    zf.write(p, f"textures/{p.name}")
                    count += 1
    return count


def main() -> int:
    parser = argparse.ArgumentParser(description="Pack Sega GT Online HD PBR + UI texture pack")
    parser.add_argument("--uncompressed", action="store_true", help="Write uncompressed RGBA8/RG8 DDS instead of BC7/BC5")
    parser.add_argument("--force", action="store_true", help="Force repack of all DDS files")
    parser.add_argument("--curated", action="store_true", help="Pack only high-impact curated PBR (roads, curbs, ground, showroom, garage, tires) + common UI with smart mip caps")
    parser.add_argument("--clean", action="store_true", help="Delete unindexed stale .dds files in binaries/textures/ after packing")
    parser.add_argument("--dry-run", action="store_true", help="Report selected texture counts without writing files")
    parser.add_argument("--workers", type=int, default=max(1, min(8, (os.cpu_count() or 4) // 2)), help="Parallel compression workers (default: auto)")
    parser.add_argument("--zip", nargs="?", const="default", metavar="OUT_ZIP", help="Also build shippable release ZIP (default: release/sega_gt_online_hd_textures.zip)")
    args = parser.parse_args()

    root = Path(__file__).resolve().parents[2]
    iso_path = root / "source" / "original" / "sega_gt_online_eu.iso"
    pbr_dir = root / "hd_textures_wip" / "PBR"
    ui_hd_dir = root / "hd_textures_wip" / "ui_hd"
    ui_hd_dir.mkdir(parents=True, exist_ok=True)
    out_dir = root / "binaries" / "textures"
    out_dir.mkdir(parents=True, exist_ok=True)

    manifest_by_hash: dict[str, dict] = {}
    manifest_path = root / "hd_textures_wip" / "all_originals" / "manifest.json"
    if manifest_path.is_file():
        mf_data = json.loads(manifest_path.read_text(encoding="utf-8"))
        for it in mf_data.get("textures", []):
            manifest_by_hash[it["hash"].lower()] = it

    texconv = None if (args.uncompressed or args.dry_run) else ensure_texconv(root)
    use_bc = texconv is not None
    expected_albedo_dxgi = DXGI_FORMAT_BC7_UNORM if use_bc else DXGI_FORMAT_R8G8B8A8_UNORM
    expected_normal_dxgi = DXGI_FORMAT_BC5_UNORM if use_bc else DXGI_FORMAT_R8G8_UNORM
    print(f"Mode: {'CURATED' if args.curated else 'ALL'} | Compression: {'BC7/BC5 via ' + str(texconv) if use_bc else ('dry-run' if args.dry_run else 'uncompressed RGBA8/RG8')}")

    hashes = read_iso_mip0_hashes(iso_path)
    lines = ["# Sega GT Online HD texture index (fnv64_mip0 base_name)"]
    indexed_stems: list[str] = []
    total_bytes = 0
    packed_pbr = 0
    packed_ui = 0

    pbr_hash_re = re.compile(r"^(.+)__([0-9a-fA-F]{16})_albedo$")
    # (stem, hex_h, src_dir, (alb_max, nrm_max, orm_max), bucket)
    pbr_jobs: list[tuple[str, str, Path, tuple[int, int, int], str]] = []
    seen_pbr_hashes: set[str] = set()
    pbr_bucket_counts: dict[str, int] = {}
    for stem in sorted(STARTER_SOURCES.keys()):
        hex_h = f"{hashes[stem]:016x}"
        caps = (2048, 1024, 512) if args.curated else (0, 0, 2048)
        pbr_jobs.append((stem, hex_h, pbr_dir, caps, "hero_root"))
        pbr_bucket_counts["hero_root"] = pbr_bucket_counts.get("hero_root", 0) + 1
        seen_pbr_hashes.add(hex_h)
    if pbr_dir.is_dir():
        for alb_png in sorted(pbr_dir.rglob("*_albedo.png")):
            m = pbr_hash_re.match(alb_png.stem)
            if not m:
                continue
            hex_h = m.group(2).lower()
            stem = f"{m.group(1)}__{hex_h}"
            if hex_h in seen_pbr_hashes:
                continue
            if args.curated:
                sel = classify_curated_pbr(stem, hex_h, alb_png.parent, pbr_dir, manifest_by_hash)
                if sel is None:
                    continue
                bucket, caps = sel
            else:
                bucket, caps = ("all", (0, 0, 2048))
            seen_pbr_hashes.add(hex_h)
            pbr_jobs.append((stem, hex_h, alb_png.parent, caps, bucket))
            pbr_bucket_counts[bucket] = pbr_bucket_counts.get(bucket, 0) + 1

    if args.curated:
        print("Curated PBR buckets:", ", ".join(f"{k}={v}" for k, v in sorted(pbr_bucket_counts.items())), f"(total={len(pbr_jobs)})")

    def png_target_dims(png_path: Path, max_dim: int) -> tuple[int, int]:
        with Image.open(png_path) as im:
            return compute_target_dims(im.width, im.height, max_dim)

    def process_pbr_job(job: tuple[str, str, Path, tuple[int, int, int], str]) -> tuple[str, str, int] | None:
        stem, hex_h, src_dir, (alb_max, nrm_max, orm_max), _bucket = job
        alb_src = src_dir / f"{stem}_albedo.png"
        nrm_src = src_dir / f"{stem}_normal.png"
        rgh_src = src_dir / f"{stem}_roughness.png"
        met_src = src_dir / f"{stem}_metalness.png"
        if not alb_src.is_file():
            return None

        alb_dst = out_dir / f"{stem}_albedo.dds"
        nrm_dst = out_dir / f"{stem}_normal.dds"
        orm_dst = out_dir / f"{stem}_orm.dds"

        try:
            alb_dims = png_target_dims(alb_src, alb_max)
            if needs_repack(alb_dst, alb_src, force=args.force, expected_dxgi=expected_albedo_dxgi, expected_dims=alb_dims):
                aw, ah, am = pack_albedo(alb_src, alb_dst, max_dim=alb_max)
                compress_dds_bc(alb_dst, "BC7_UNORM", texconv)
                print(f"Packed PBR albedo {stem}: {aw}x{ah} ({am} mips){' [BC7]' if use_bc else ''}", flush=True)
            if nrm_src.is_file():
                nrm_dims = png_target_dims(nrm_src, nrm_max)
                if needs_repack(nrm_dst, nrm_src, force=args.force, expected_dxgi=expected_normal_dxgi, expected_dims=nrm_dims):
                    nw, nh, nm = pack_normal(nrm_src, nrm_dst, max_dim=nrm_max)
                    compress_dds_bc(nrm_dst, "BC5_UNORM", texconv)
                    print(f"Packed PBR normal {stem}: {nw}x{nh} ({nm} mips){' [BC5]' if use_bc else ''}", flush=True)
            if rgh_src.is_file() and met_src.is_file() and nrm_src.is_file():
                orm_dims = png_target_dims(rgh_src, orm_max)
                if needs_repack(orm_dst, rgh_src, met_src, nrm_src, force=args.force, expected_dxgi=expected_albedo_dxgi, expected_dims=orm_dims):
                    ow, oh, om = pack_orm(rgh_src, met_src, nrm_src, orm_dst, max_dim=orm_max)
                    compress_dds_bc(orm_dst, "BC7_UNORM", texconv)
                    print(f"Packed PBR ORM    {stem}: {ow}x{oh} ({om} mips){' [BC7]' if use_bc else ''}", flush=True)
        except Exception as exc:
            print(f"[skip] PBR {stem} (likely mid-write): {exc}", flush=True)
            return None

        sz = sum(p.stat().st_size for p in (alb_dst, nrm_dst, orm_dst) if p.is_file())
        return (stem, hex_h, sz)

    if not args.dry_run:
        pbr_results: list[tuple[str, str, int]] = []
        if args.workers > 1 and len(pbr_jobs) > 1:
            with ThreadPoolExecutor(max_workers=args.workers) as pool:
                for res in pool.map(process_pbr_job, pbr_jobs):
                    if res is not None:
                        pbr_results.append(res)
        else:
            for job in pbr_jobs:
                res = process_pbr_job(job)
                if res is not None:
                    pbr_results.append(res)

        for stem, hex_h, sz in pbr_results:
            total_bytes += sz
            lines.append(f"{hex_h} {stem}")
            for alias_h in PBR_HASH_ALIASES.get(hex_h, []):
                lines.append(f"{alias_h} {stem}")
            indexed_stems.append(stem)
            packed_pbr += 1

    # Also pack any remade HD UI PNGs in hd_textures_wip/ui_hd/ named:
    #   <stem>__<16hex>.png       (raw Xbox orientation, e.g. spr_title00__485c6ad1b6ed8505.png)
    #   <stem>__<16hex>__up.png   (upright PNGs — auto-flipped vertically back to Xbox sprite orientation)
    #   sheet_01_panels_and_logos.png / sheet_02_buttons_and_icons.png (GPT image-gen sheets auto-sliced via gpt_sheets/manifest.json)
    # and any stitched upright 640x480 title backgrounds (auto-sliced back into 4 seamless Xbox tiles).
    sheets_manifest_path = root / "hd_textures_wip" / "gpt_sheets" / "manifest.json"
    sheet_manifests: dict[str, dict] = {}
    if sheets_manifest_path.is_file():
        for entry in json.loads(sheets_manifest_path.read_text(encoding="utf-8")):
            sheet_manifests[entry["sheet"].lower()] = entry

    hash_re = re.compile(r"^(.+)__([0-9a-fA-F]{16})(__up)?$")
    seen_hashes: set[str] = set()
    ui_max_dim = 1024 if args.curated else 0
    # Explicit per-hash artwork takes precedence over tiles cut from composite images.
    ordered_ui_pngs = sorted(ui_hd_dir.rglob("*.png"), key=lambda p: (
        p.stem.lower() in sheet_manifests,
        p.stem.lower() in STITCHED_TITLE_BACKGROUNDS,
        p,
    ))
    single_ui_jobs: list[tuple[Path, str, str, bool]] = []
    sheet_ui_count = 0
    stitched_ui_count = 0
    for png in ordered_ui_pngs:
        if args.curated and png.parent != ui_hd_dir:
            rel_grp = png.relative_to(ui_hd_dir).parts[0].lower()
            if rel_grp not in CURATED_UI_GROUPS:
                continue
        if png.stem.lower() in sheet_manifests:
            meta = sheet_manifests[png.stem.lower()]
            cw, ch = meta["canvas"]
            src_sheet = None
            for sp in meta["sprites"]:
                hex_hash = sp["hash"].lower()
                if hex_hash in seen_hashes:
                    continue
                seen_hashes.add(hex_hash)
                sheet_ui_count += 1
                if args.dry_run:
                    continue
                stem = f"ui_{sp['name']}__{hex_hash}"
                alb_dst = out_dir / f"{stem}_albedo.dds"
                ow, oh = sp["orig_size"]
                tw, th = compute_target_dims(ow * 4, oh * 4, ui_max_dim)
                if needs_repack(alb_dst, png, force=args.force, expected_dxgi=expected_albedo_dxgi, expected_dims=(tw, th)):
                    if src_sheet is None:
                        src_sheet = Image.open(png).convert("RGBA")
                    sw, sh = src_sheet.size
                    sx, sy = sw / float(cw), sh / float(ch)
                    x0, y0, x1, y1 = sp["box"]
                    crop = src_sheet.crop((
                        int(round(x0 * sx)),
                        int(round(y0 * sy)),
                        int(round(x1 * sx)),
                        int(round(y1 * sy)),
                    ))
                    if crop.size != (tw, th):
                        crop = crop.resize((tw, th), Image.Resampling.LANCZOS)
                    crop = crop.transpose(Image.Transpose.FLIP_TOP_BOTTOM)
                    aw, ah, am = pack_albedo_image(crop, alb_dst)
                    compress_dds_bc(alb_dst, "BC7_UNORM", texconv)
                    print(f"Packed UI  sheet  {stem}: {aw}x{ah} ({am} mips){' [BC7]' if use_bc else ''}")
                total_bytes += alb_dst.stat().st_size
                lines.append(f"{hex_hash} {stem}")
                indexed_stems.append(stem)
                packed_ui += 1
            continue
        if png.stem.lower() in STITCHED_TITLE_BACKGROUNDS:
            tiles = STITCHED_TITLE_BACKGROUNDS[png.stem.lower()]
            scale = 4
            canvas = None
            for tile_name, hex_hash, (x0, y0, x1, y1) in tiles:
                if hex_hash in seen_hashes:
                    continue
                seen_hashes.add(hex_hash)
                stitched_ui_count += 1
                if args.dry_run:
                    continue
                stem = f"ui_{tile_name}__{hex_hash}"
                alb_dst = out_dir / f"{stem}_albedo.dds"
                if needs_repack(alb_dst, png, force=args.force, expected_dxgi=expected_albedo_dxgi):
                    if canvas is None:
                        src_im = Image.open(png).convert("RGBA")
                        scale = 4 if args.curated else (8 if src_im.width >= 3840 else 4)
                        canvas_w, canvas_h = 640 * scale, 512 * scale
                        visible_h = 480 * scale
                        if src_im.size != (canvas_w, visible_h):
                            src_im = src_im.resize((canvas_w, visible_h), Image.Resampling.LANCZOS)
                        pad_alpha = 0 if "career_hub" in png.stem.lower() else 255
                        canvas = Image.new("RGBA", (canvas_w, canvas_h), (0, 0, 0, pad_alpha))
                        canvas.paste(src_im, (0, 0))
                    tile_im = canvas.crop((x0 * scale, y0 * scale, x1 * scale, y1 * scale))
                    tile_im = tile_im.transpose(Image.Transpose.FLIP_TOP_BOTTOM)
                    aw, ah, am = pack_albedo_image(tile_im, alb_dst)
                    compress_dds_bc(alb_dst, "BC7_UNORM", texconv)
                    print(f"Packed UI  tile   {stem}: {aw}x{ah} ({am} mips){' [BC7]' if use_bc else ''}")
                total_bytes += alb_dst.stat().st_size
                lines.append(f"{hex_hash} {stem}")
                indexed_stems.append(stem)
                packed_ui += 1
            continue
        m = hash_re.match(png.stem)
        if not m:
            continue
        base_name, hex_hash, is_upright = m.group(1), m.group(2).lower(), bool(m.group(3))
        if hex_hash in seen_hashes or hex_hash in seen_pbr_hashes:
            continue
        seen_hashes.add(hex_hash)
        single_ui_jobs.append((png, f"ui_{base_name}__{hex_hash}", hex_hash, is_upright))

    if args.dry_run:
        alias_cnt = sum(len(PBR_HASH_ALIASES.get(j[1], [])) for j in pbr_jobs)
        print(f"Dry-run summary: {len(pbr_jobs)} PBR sets (+{alias_cnt} aliases = {len(pbr_jobs) + alias_cnt} hashes) + {len(single_ui_jobs) + sheet_ui_count + stitched_ui_count} UI sprites.")
        return 0

    def process_ui_job(job: tuple[Path, str, str, bool]) -> tuple[str, str, int] | None:
        png, stem, hex_hash, is_upright = job
        alb_dst = out_dir / f"{stem}_albedo.dds"
        try:
            ui_dims = png_target_dims(png, ui_max_dim)
            if needs_repack(alb_dst, png, force=args.force, expected_dxgi=expected_albedo_dxgi, expected_dims=ui_dims):
                im = Image.open(png)
                if is_upright:
                    im = im.transpose(Image.Transpose.FLIP_TOP_BOTTOM)
                aw, ah, am = pack_albedo_image(im, alb_dst, max_dim=ui_max_dim)
                compress_dds_bc(alb_dst, "BC7_UNORM", texconv)
                print(f"Packed UI  albedo {stem}: {aw}x{ah} ({am} mips){' [flipped]' if is_upright else ''}{' [BC7]' if use_bc else ''}", flush=True)
        except Exception as exc:
            print(f"[skip] UI  {png.name} (likely mid-write): {exc}", flush=True)
            return None
        return (stem, hex_hash, alb_dst.stat().st_size)

    if args.workers > 1 and len(single_ui_jobs) > 1:
        with ThreadPoolExecutor(max_workers=args.workers) as pool:
            ui_results = [r for r in pool.map(process_ui_job, single_ui_jobs) if r is not None]
    else:
        ui_results = [r for r in (process_ui_job(j) for j in single_ui_jobs) if r is not None]

    for stem, hex_hash, sz in ui_results:
        total_bytes += sz
        lines.append(f"{hex_hash} {stem}")
        indexed_stems.append(stem)
        packed_ui += 1

    (out_dir / "index.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"Done: {packed_pbr} PBR sets + {packed_ui} UI textures indexed in {out_dir} ({total_bytes / (1024*1024):.1f} MB total).")

    if args.clean:
        keep_files = {"index.txt"}
        for stem in indexed_stems:
            for suffix in ("_albedo.dds", "_normal.dds", "_orm.dds"):
                keep_files.add(f"{stem}{suffix}")
        removed = 0
        freed = 0
        for p in out_dir.glob("*.dds"):
            if p.name not in keep_files:
                freed += p.stat().st_size
                p.unlink()
                removed += 1
        print(f"Cleaned {removed} unindexed DDS files from {out_dir} (freed {freed / (1024*1024):.1f} MB).")

    if args.zip:
        zip_path = root / "release" / "sega_gt_online_hd_textures.zip" if args.zip == "default" else Path(args.zip)
        nfiles = write_release_zip(out_dir, zip_path, indexed_stems)
        print(f"Packaged release archive: {zip_path} ({nfiles} DDS + index.txt, {zip_path.stat().st_size / (1024*1024):.1f} MB)")

    return 0


if __name__ == "__main__":
    sys.exit(main())
