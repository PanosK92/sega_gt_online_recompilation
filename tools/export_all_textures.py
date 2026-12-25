"""Export EVERY unique texture in Sega GT Online (source/original/sega_gt_online_eu.iso)
into hd_textures_wip/all_originals/ with a complete manifest.json for batch AI
recreation and PBR material generation.

Key runtime invariants preserved:
  - Every texture is deduplicated by its exact runtime mip-0 FNV-64 hash
    (matching XboxGraphics::upload_guest_texture in src/render/xbox_textures.cpp).
  - Non-UI 3D textures (pbr_3d) are exported in RAW Xbox orientation as:
        hd_textures_wip/all_originals/pbr_3d/<category>/<name>__<hash>.png
    Matching outputs go to:
        hd_textures_wip/PBR/<category>/<name>__<hash>_albedo.png
        hd_textures_wip/PBR/<category>/<name>__<hash>_normal.png
        hd_textures_wip/PBR/<category>/<name>__<hash>_roughness.png
        hd_textures_wip/PBR/<category>/<name>__<hash>_metalness.png
  - UI/HUD sprites (afs/sprite.afs) are Morton-unswizzled (if RAW32) and flipped
    UPRIGHT as:
        hd_textures_wip/all_originals/ui/<group>/<name>__<hash>__up.png
    Matching outputs go to:
        hd_textures_wip/ui_hd/<group>/<name>__<hash>__up.png
    (pack_hd_textures.py automatically flips __up.png back to Xbox UV layout.)

Usage:
    python source/tools/export_all_textures.py
"""
from __future__ import annotations

import argparse
from collections import Counter
import io
import json
from pathlib import Path
import re
import struct
import sys
import zipfile
import numpy as np
from PIL import Image


def fnv64(data: bytes) -> int:
    h = 0xCBF29CE484222325
    for b in data:
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def unswizzle_2d(buf: bytes, w: int, h: int, bpp: int) -> bytes:
    expected = w * h * bpp
    if len(buf) < expected:
        buf = buf + b"\x00" * (expected - len(buf))
    arr = np.frombuffer(buf[:expected], dtype=np.uint8).reshape(w * h, bpp)
    xs = np.arange(w, dtype=np.int64)
    ys = np.arange(h, dtype=np.int64)
    xx, yy = np.meshgrid(xs, ys)
    idx = np.zeros_like(xx, dtype=np.int64)
    bit = 1
    out_bit = 1
    mx, my = w, h
    while mx > 1 or my > 1:
        if mx > 1:
            idx |= np.where((xx & bit) != 0, out_bit, 0)
            out_bit <<= 1
            mx >>= 1
        if my > 1:
            idx |= np.where((yy & bit) != 0, out_bit, 0)
            out_bit <<= 1
            my >>= 1
        bit <<= 1
    return arr[idx].tobytes()


def decode_xbox_dds(raw: bytes) -> tuple[Image.Image, int, str, int, int]:
    h, w = struct.unpack_from("<II", raw, 12)
    fourcc = raw[84:88]
    bpp = struct.unpack_from("<I", raw, 88)[0]
    if fourcc == b"DXT1":
        mip0_sz = ((w + 3) // 4) * ((h + 3) // 4) * 8
        mip0 = raw[128 : 128 + mip0_sz]
        im = Image.open(io.BytesIO(raw)).convert("RGBA")
        fmt = "DXT1"
    elif fourcc in (b"DXT3", b"DXT5"):
        mip0_sz = ((w + 3) // 4) * ((h + 3) // 4) * 16
        mip0 = raw[128 : 128 + mip0_sz]
        im = Image.open(io.BytesIO(raw)).convert("RGBA")
        fmt = fourcc.decode("ascii")
    elif bpp == 32:
        mip0_sz = w * h * 4
        mip0 = raw[128 : 128 + mip0_sz]
        lin = unswizzle_2d(mip0, w, h, 4) if (w > 1 or h > 1) else mip0
        im = Image.frombytes("RGBA", (w, h), lin, "raw", "BGRA")
        fmt = "RAW32"
    elif bpp == 16:
        mip0_sz = w * h * 2
        mip0 = raw[128 : 128 + mip0_sz]
        try:
            im = Image.open(io.BytesIO(raw)).convert("RGBA")
        except Exception:
            lin = unswizzle_2d(mip0, w, h, 2) if (w > 1 or h > 1) else mip0
            px = np.frombuffer(lin, dtype=np.uint16).reshape(h, w)
            rm, gm, bm, am = struct.unpack_from("<4I", raw, 92)
            if am == 0xF000:  # A4R4G4B4
                r = (((px >> 8) & 0xF) * 17).astype(np.uint8)
                g = (((px >> 4) & 0xF) * 17).astype(np.uint8)
                b = ((px & 0xF) * 17).astype(np.uint8)
                a = (((px >> 12) & 0xF) * 17).astype(np.uint8)
            elif am == 0x8000:  # A1R5G5B5
                r = (((px >> 10) & 0x1F) * 255 // 31).astype(np.uint8)
                g = (((px >> 5) & 0x1F) * 255 // 31).astype(np.uint8)
                b = ((px & 0x1F) * 255 // 31).astype(np.uint8)
                a = np.where((px & 0x8000) != 0, 255, 0).astype(np.uint8)
            else:  # R5G6B5
                r = (((px >> 11) & 0x1F) * 255 // 31).astype(np.uint8)
                g = (((px >> 5) & 0x3F) * 255 // 63).astype(np.uint8)
                b = ((px & 0x1F) * 255 // 31).astype(np.uint8)
                a = np.full((h, w), 255, dtype=np.uint8)
            im = Image.fromarray(np.stack([r, g, b, a], axis=-1), mode="RGBA")
        fmt = "RAW16"
    else:
        raise ValueError(f"Unsupported DDS format: fourcc={fourcc!r} bpp={bpp}")
    return im, fnv64(mip0), fmt, w, h


def read_iso_files(iso_path: Path) -> tuple[object, int, dict[str, tuple[int, int]]]:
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
            l, r, fsec, fsz, attr, nlen = struct.unpack_from("<HHIIBB", buf, o)
            name = buf[o + 14 : o + 14 + nlen].decode("ascii", "replace")
            path = f"{prefix}/{name}" if prefix else name
            if attr & 0x10:
                if fsec and fsz:
                    walk(fsec, fsz, path)
            else:
                files[path.lower()] = (fsec, fsz)
            if l and l != 0xFFFF:
                visit(l * 4)
            if r and r != 0xFFFF:
                visit(r * 4)

        visit(0)

    walk(root_sec, root_sz)
    return f, xiso_base, files


def sanitize_name(name: str) -> str:
    stem = Path(name).stem
    clean = re.sub(r"[^A-Za-z0-9._-]+", "_", stem).strip("._-")
    return (clean[:48] if clean else "tex").lower()


def classify_3d_category(afs_stem: str) -> str:
    s = afs_stem.lower()
    if s.startswith("course"):
        return "courses"
    if s.startswith("show") or s.startswith("garage"):
        return "showroom_garage"
    if s in ("parts", "driver", "prize", "prize2", "common", "kage", "effect", "adver", "ranking", "gathering", "video", "game01", "sndpack", "fontpack"):
        return "effects_misc" if s in ("effect", "kage", "common", "adver", "ranking", "gathering", "video", "game01", "sndpack", "fontpack") else "parts_driver"
    if s.startswith("test"):
        return "effects_misc"
    return "cars"


def is_tileable_hint(dds_name: str, category: str) -> bool:
    n = dds_name.lower()
    tile_tokens = (
        "romen", "road", "rd0", "rdsd", "rokata", "shiba", "siba", "kusa",
        "suna", "gravel", "zebra", "enseki", "jimen", "yuka", "kabe", "wall",
        "floor", "hodou", "dote", "tire", "tread", "asphalt", "concrete",
        "brick", "tile", "fence", "ami", "net", "sky", "kumo", "cloud",
        "water", "mizu", "sea", "umi", "snow", "yuki", "rock", "iwa", "wood",
    )
    if any(tok in n for tok in tile_tokens):
        return True
    return category in ("courses", "showroom_garage") and ("_m." in n or n.endswith("_m.dds"))


def recommended_target_size(kind: str, category: str, dds_name: str, w: int, h: int, occ: int) -> list[int]:
    if w <= 4 and h <= 4:
        return [w, h]
    if kind == "ui":
        scale = 4
        tw, th = min(2048, max(w * scale, 64)), min(2048, max(h * scale, 64))
        # Preserve exact aspect ratio of original UI sprite
        if w != h:
            factor = min(2048 / max(w, h), 4.0)
            tw = max(4, int(round(w * factor / 4.0)) * 4)
            th = max(4, int(round(h * factor / 4.0)) * 4)
        return [tw, th]

    # 3D PBR tiers: hero surfaces & high-reuse textures get 2K (2048), normal surfaces get 1K (1024),
    # tiny details (<=32px) get 512 so total pack stays razor-sharp without bloating to hundreds of GB.
    n = dds_name.lower()
    is_hero = (
        category == "showroom_garage"
        or occ >= 4
        or max(w, h) >= 256
        or any(k in n for k in ("romen", "road", "shiba", "siba", "kusa", "yuka", "jimen", "kabe", "zebra", "tire", "wheel", "body", "sky"))
    )
    max_target = 2048 if is_hero else (1024 if max(w, h) >= 64 else 512)
    scale = min(max_target / max(w, h), 16.0)
    tw = max(64, int(round(w * scale / 4.0)) * 4)
    th = max(64, int(round(h * scale / 4.0)) * 4)
    # Snap power-of-two textures to power-of-two dimensions for cleanest mipmaps
    def snap_pow2(v: int) -> int:
        p = 1
        while p * 2 <= v:
            p *= 2
        return p * 2 if (v - p) > (p * 2 - v) else p
    if (w & (w - 1)) == 0 and (h & (h - 1)) == 0:
        tw = min(max_target, max(64, snap_pow2(tw)))
        th = min(max_target, max(64, snap_pow2(th)))
    return [tw, th]


def collect_done_hashes(root: Path) -> set[str]:
    done: set[str] = set()
    index_txt = root / "binaries" / "textures" / "index.txt"
    if index_txt.is_file():
        for line in index_txt.read_text(encoding="utf-8", errors="ignore").splitlines():
            s = line.strip()
            if not s or s.startswith("#") or s.startswith(";"):
                continue
            parts = s.split()
            if len(parts) >= 2 and re.fullmatch(r"[0-9a-fA-F]{16}", parts[0]):
                done.add(parts[0].lower())
    hash_re = re.compile(r"__([0-9a-fA-F]{16})(?:_albedo|__up)?$")
    for folder in (root / "hd_textures_wip" / "PBR", root / "hd_textures_wip" / "ui_hd"):
        if folder.is_dir():
            for p in folder.rglob("*.png"):
                m = hash_re.search(p.stem)
                if m:
                    done.add(m.group(1).lower())
    return done


def main() -> int:
    parser = argparse.ArgumentParser(description="Export every unique texture from sega_gt_online_eu.iso + manifest.json")
    parser.add_argument("--overwrite", action="store_true", help="Re-write PNGs even if already exported")
    args = parser.parse_args()

    root = Path(__file__).resolve().parents[2]
    iso_path = root / "source" / "original" / "sega_gt_online_eu.iso"
    out_root = root / "hd_textures_wip" / "all_originals"
    out_root.mkdir(parents=True, exist_ok=True)

    done_hashes = collect_done_hashes(root)
    f, xiso_base, files = read_iso_files(iso_path)
    afs_files = sorted(k for k in files if k.endswith(".afs"))

    # First pass: catalog every unique hash and all its occurrences across the entire disc.
    records: dict[str, dict] = {}
    raw_blobs: dict[str, bytes] = {}

    for afs_rel in afs_files:
        sec, sz = files[afs_rel]
        f.seek(xiso_base + sec * 2048)
        afs = f.read(sz)
        if len(afs) < 8 or afs[:3] != b"AFS":
            continue
        cnt = struct.unpack_from("<I", afs, 4)[0]
        dir_off = struct.unpack_from("<I", afs, 8 + cnt * 8)[0] if 8 + cnt * 8 + 4 <= len(afs) else 0
        afs_stem = Path(afs_rel).stem.lower()
        is_sprite_afs = afs_stem == "sprite"
        is_font_afs = afs_stem == "fontpack"

        def record_dds(raw: bytes, entry_name: str, dds_name: str) -> None:
            if len(raw) < 128 or raw[:4] != b"DDS ":
                return
            h_px, w_px = struct.unpack_from("<II", raw, 12)
            fourcc = raw[84:88]
            bpp = struct.unpack_from("<I", raw, 88)[0]
            if fourcc == b"DXT1":
                mip0_sz = ((w_px + 3) // 4) * ((h_px + 3) // 4) * 8
            elif fourcc in (b"DXT3", b"DXT5"):
                mip0_sz = ((w_px + 3) // 4) * ((h_px + 3) // 4) * 16
            else:
                mip0_sz = w_px * h_px * max(1, bpp // 8)
            if 128 + mip0_sz > len(raw):
                return
            hv = f"{fnv64(raw[128 : 128 + mip0_sz]):016x}"
            src_ref = f"{afs_stem}.afs/{entry_name}/{dds_name}" if entry_name else f"{afs_stem}.afs/{dds_name}"
            if hv not in records:
                kind = "ui" if is_sprite_afs else "pbr_3d"
                if is_sprite_afs:
                    group = sanitize_name(entry_name) if entry_name else "misc"
                else:
                    group = classify_3d_category(afs_stem)
                is_font = is_font_afs or ("ascii" in entry_name.lower()) or ("font" in dds_name.lower() and is_sprite_afs)
                records[hv] = {
                    "hash": hv,
                    "primary_name": dds_name,
                    "clean_name": sanitize_name(dds_name),
                    "kind": kind,
                    "category": group,
                    "is_font": is_font,
                    "sources": [src_ref],
                }
                raw_blobs[hv] = raw
            else:
                rec = records[hv]
                if len(rec["sources"]) < 32 and src_ref not in rec["sources"]:
                    rec["sources"].append(src_ref)
                rec["occurrence_count"] = rec.get("occurrence_count", 1) + 1
                # Prefer classifying as pbr_3d if shared with a 3D course/car archive
                if not is_sprite_afs and rec["kind"] == "ui":
                    rec["kind"] = "pbr_3d"
                    rec["category"] = classify_3d_category(afs_stem)

        for i in range(cnt):
            if 8 + (i + 1) * 8 > len(afs):
                break
            eoff, esz = struct.unpack_from("<II", afs, 8 + i * 8)
            if eoff + esz > len(afs) or esz < 4:
                continue
            ename = ""
            if dir_off and dir_off + (i + 1) * 48 <= len(afs):
                ename = afs[dir_off + i * 48 : dir_off + i * 48 + 32].split(b"\x00", 1)[0].decode("ascii", "replace")
            blob = afs[eoff : eoff + esz]
            if blob[:4] == b"PK\x03\x04":
                try:
                    with zipfile.ZipFile(io.BytesIO(blob)) as zf:
                        for info in zf.infolist():
                            if info.filename.lower().endswith(".dds"):
                                record_dds(zf.read(info), ename, Path(info.filename).name)
                except Exception:
                    continue
            elif blob[:4] == b"DDS ":
                record_dds(blob, "", ename or f"entry_{i}.dds")

    f.close()

    # Second pass: decode, analyze, and export PNGs.
    manifest_entries: list[dict] = []
    status_counts: Counter[str] = Counter()
    kind_counts: Counter[str] = Counter()
    decode_errors = 0

    for hv, rec in sorted(records.items(), key=lambda kv: (kv[1]["kind"], kv[1]["category"], kv[1]["clean_name"], kv[0])):
        raw = raw_blobs[hv]
        try:
            im, decoded_h, fmt, w, h = decode_xbox_dds(raw)
            assert f"{decoded_h:016x}" == hv
        except Exception as exc:
            decode_errors += 1
            print(f"[warn] decode failed for {hv} ({rec['primary_name']}): {exc}")
            continue

        arr = np.asarray(im, dtype=np.uint8)
        alpha = arr[..., 3]
        min_alpha = int(alpha.min())
        has_alpha = min_alpha < 250
        rgb_diff = int(np.max(np.abs(arr[..., 0].astype(np.int16) - arr[..., 1].astype(np.int16)))) + \
                   int(np.max(np.abs(arr[..., 1].astype(np.int16) - arr[..., 2].astype(np.int16))))
        is_grayscale = rgb_diff <= 6
        is_solid = bool(np.all(arr == arr[0, 0]))
        occ = rec.get("occurrence_count", 1)
        kind = rec["kind"]
        cat = rec["category"]
        stem = f"{rec['clean_name']}__{hv}"

        if w <= 4 and h <= 4:
            status = "skip_stub"
        elif rec["is_font"]:
            status = "skip_font"
        elif hv in done_hashes:
            status = "already_done"
        else:
            status = "todo"

        if kind == "ui":
            rel_orig = Path("ui") / cat / f"{stem}__up.png"
            out_im = im.transpose(Image.Transpose.FLIP_TOP_BOTTOM)
            expected_outputs = {
                "albedo": f"hd_textures_wip/ui_hd/{cat}/{stem}__up.png",
            }
            tileable = False
        else:
            rel_orig = Path("pbr_3d") / cat / f"{stem}.png"
            out_im = im
            expected_outputs = {
                "albedo": f"hd_textures_wip/PBR/{cat}/{stem}_albedo.png",
                "normal": f"hd_textures_wip/PBR/{cat}/{stem}_normal.png",
                "roughness": f"hd_textures_wip/PBR/{cat}/{stem}_roughness.png",
                "metalness": f"hd_textures_wip/PBR/{cat}/{stem}_metalness.png",
            }
            tileable = is_tileable_hint(rec["primary_name"], cat)

        orig_abs = out_root / rel_orig
        orig_abs.parent.mkdir(parents=True, exist_ok=True)
        if args.overwrite or not orig_abs.is_file():
            out_im.save(orig_abs)

        # Priority 1 = highest-impact player-facing textures, 2 = core 3D/UI, 3 = small/rare/effects
        if status != "todo":
            priority = 0
        elif kind == "pbr_3d" and (cat in ("showroom_garage", "courses") or occ >= 3 or max(w, h) >= 256):
            priority = 1
        elif kind == "ui" and any(k in cat for k in ("title", "mainmenu", "menucommon", "meter", "race", "carselect", "courseselect", "carshop", "garage", "maker")):
            priority = 1
        elif cat in ("cars", "parts_driver") or max(w, h) >= 128:
            priority = 2
        else:
            priority = 3

        target_size = recommended_target_size(kind, cat, rec["primary_name"], w, h, occ)
        manifest_entries.append({
            "hash": hv,
            "stem": stem,
            "kind": kind,
            "category": cat,
            "status": status,
            "priority": priority,
            "width": w,
            "height": h,
            "recommended_size": target_size,
            "format": fmt,
            "has_alpha": has_alpha,
            "min_alpha": min_alpha,
            "is_grayscale": is_grayscale,
            "is_solid_color": is_solid,
            "tileable_hint": tileable,
            "occurrence_count": occ,
            "orig_png": f"hd_textures_wip/all_originals/{rel_orig.as_posix()}",
            "expected_outputs": expected_outputs,
            "sources": rec["sources"],
        })
        status_counts[status] += 1
        kind_counts[f"{kind}:{status}"] += 1

    # Sort manifest by priority (1 -> 2 -> 3 -> done/skip), then reuse count descending
    manifest_entries.sort(key=lambda e: (e["priority"] if e["priority"] > 0 else 9, -e["occurrence_count"], e["kind"], e["category"], e["stem"]))

    manifest_path = out_root / "manifest.json"
    manifest_path.write_text(json.dumps({
        "game": "Sega GT Online (Original Xbox)",
        "total_unique_textures": len(manifest_entries),
        "counts_by_status": dict(status_counts),
        "counts_by_kind_status": dict(kind_counts),
        "textures": manifest_entries,
    }, indent=2), encoding="utf-8")

    summary_lines = [
        "Sega GT Online — Complete Texture Export Summary",
        "================================================",
        f"Total unique textures exported : {len(manifest_entries)}",
        f"Decode errors                  : {decode_errors}",
        "",
        "By status:",
    ]
    for k, v in sorted(status_counts.items()):
        summary_lines.append(f"  {k:16s}: {v:5d}")
    summary_lines.append("")
    summary_lines.append("By kind & status:")
    for k, v in sorted(kind_counts.items()):
        summary_lines.append(f"  {k:24s}: {v:5d}")
    summary_lines.append("")
    cat_todo = Counter(f"{e['kind']}/{e['category']}" for e in manifest_entries if e["status"] == "todo")
    summary_lines.append("Remaining TODO by kind/category (top 25):")
    for k, v in cat_todo.most_common(25):
        summary_lines.append(f"  {k:36s}: {v:5d}")

    summary_text = "\n".join(summary_lines) + "\n"
    (out_root / "summary.txt").write_text(summary_text, encoding="utf-8")
    print(summary_text)
    print(f"Wrote manifest: {manifest_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
