"""List pending art in manifest order. After writing and visually reviewing a batch
of PNGs at its manifest paths, run with --accept HASH [HASH ...] to validate,
pack, check the DDS files and record the batch. Safe to retry after interruption.
"""
import argparse
import json
import struct
import subprocess
import sys
from pathlib import Path
from tempfile import NamedTemporaryFile

import numpy as np
from PIL import Image, ImageChops, ImageDraw

ROOT = Path(__file__).resolve().parents[2]
WIP = ROOT / "hd_textures_wip"
LEDGER = WIP / "remaster_progress.json"
MODES = {"albedo": "RGBA", "normal": "RGB", "roughness": "L", "metalness": "L"}


def validate_pngs(entry):
    with Image.open(ROOT / entry["orig_png"]) as original:
        size = None
        for channel, path in entry["expected_outputs"].items():
            with Image.open(ROOT / path) as image:
                image.load()
                w, h = image.size
                if image.format != "PNG" or image.mode != MODES[channel]:
                    raise ValueError(f"{path}: expected {MODES[channel]} PNG")
                if size and size != image.size:
                    raise ValueError(f"{path}: inconsistent map sizes")
                size = image.size
                if w % 4 or h % 4 or w * original.height != h * original.width:
                    raise ValueError(f"{path}: invalid dimensions {size}")
                if any(a < b for a, b in zip(size, entry["recommended_size"])):
                    raise ValueError(f"{path}: below recommended dimensions")
                if channel == "albedo":
                    alpha = original.convert("RGBA").getchannel("A").resize(size, Image.Resampling.NEAREST)
                    if ImageChops.difference(alpha, image.getchannel("A")).getbbox():
                        raise ValueError(f"{path}: alpha mismatch")
                if channel == "normal":
                    for top in range(0, h, 128):
                        strip = image.crop((0, top, w, min(h, top + 128)))
                        normals = np.asarray(strip, dtype=np.float32) / 127.5 - 1
                        squared_length = np.sum(normals * normals, axis=2)
                        # Rounding each component to eight bits perturbs the
                        # squared unit length by up to approximately 0.014.
                        if np.max(abs(squared_length - 1)) > .015 or np.min(normals[:, :, 2]) < 0:
                            raise ValueError(f"{path}: invalid tangent-space normal near row {top}")
    return size


def verify_dds(path, fmt, size):
    with path.open("rb") as stream:
        header = stream.read(148)
    if header[:4] != b"DDS " or header[84:88] != b"DX10" or len(header) != 148:
        raise ValueError(f"{path}: missing DX10 header")
    h, w = struct.unpack_from("<II", header, 12)
    mips = struct.unpack_from("<I", header, 28)[0]
    if (w, h) != size or struct.unpack_from("<I", header, 128)[0] != fmt or mips != max(size).bit_length():
        raise ValueError(f"{path}: unexpected dimensions, format or mip count")
    length = 148
    for level in range(mips):
        length += 16 * ((max(1, w >> level) + 3) // 4) * ((max(1, h >> level) + 3) // 4)
    if length != path.stat().st_size:
        raise ValueError(f"{path}: invalid compressed mip chain length")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--accept", nargs="+", metavar="HASH")
    parser.add_argument("--limit", type=int, default=12)
    parser.add_argument("--sheet", type=Path, help="Save a contact sheet of the next pending originals")
    args = parser.parse_args()
    manifest = json.loads((WIP / "all_originals/manifest.json").read_text(encoding="utf-8"))
    todo = {e["hash"]: e for e in manifest["textures"] if e["status"] == "todo"}
    ledger = json.loads(LEDGER.read_text(encoding="utf-8")) if LEDGER.exists() else {}
    if args.accept:
        entries = [todo[key] for key in dict.fromkeys(args.accept)]
        sizes = {e["hash"]: validate_pngs(e) for e in entries}
        subprocess.run([sys.executable, str(ROOT / "source/tools/pack_hd_textures.py"), "--workers", "8"], check=True)
        runtime = ROOT / "binaries/textures"
        index = dict(line.split() for line in (runtime / "index.txt").read_text().splitlines() if line and not line.startswith("#"))
        for e in entries:
            key = e["hash"]
            stem = index[key]
            expected_stem = ("ui_" if e["kind"] == "ui" else "") + e["stem"]
            if stem != expected_stem:
                raise ValueError(f"{key}: expected runtime stem {expected_stem}, found {stem}")
            channels = {"albedo": 98}
            if e["kind"] == "pbr_3d":
                channels.update(normal=83, orm=98)
            for channel, fmt in channels.items():
                verify_dds(runtime / f"{stem}_{channel}.dds", fmt, sizes[key])
            ledger[key] = {"stem": e["stem"], "size": sizes[key], "runtime_stem": stem}
        with NamedTemporaryFile(mode="w", encoding="utf-8", dir=WIP, delete=False) as temp:
            json.dump(ledger, temp, indent=2)
            temp.write("\n")
        Path(temp.name).replace(LEDGER)
    pending = [e for key, e in todo.items() if key not in ledger]
    print(f"{len(ledger)} reviewed and packed, {len(pending)} pending")
    upcoming = pending[:args.limit]
    if args.sheet and upcoming:
        columns = min(len(upcoming), 8)
        rows = (len(upcoming) + columns - 1) // columns
        sheet = Image.new("RGB", (columns * 168, rows * 116), "#444444")
        labels = ImageDraw.Draw(sheet)
    for i, e in enumerate(upcoming):
        print(f"{i}  {e['priority']}  {e['stem']}  {e['sources'][0]}")
        if args.sheet:
            with Image.open(ROOT / e["orig_png"]) as original:
                scale = min(152 / original.width, 88 / original.height)
                size = tuple(max(1, round(n * scale)) for n in original.size)
                preview = original.convert("RGBA").resize(size, Image.Resampling.NEAREST)
            x, y = i % columns * 168, i // columns * 116
            sheet.paste(preview, (x, y), preview)
            labels.text((x, y + 90), f"{i} {e['stem'].split('__')[0]}")
    if args.sheet and upcoming:
        sheet.save(args.sheet)


if __name__ == "__main__":
    main()
