"""Author a reviewed selection of single-material 3D textures from scanned swatches.

Pass HASH=MATERIAL assignments in manifest order after inspecting the original UVs.
Use a separate art pass for atlases containing several materials. The resulting PNGs
can be reviewed on the contact sheet before remaster_batch.py packs the selection.
"""
import argparse
import json
from math import ceil, gcd
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw
from scipy.ndimage import distance_transform_edt, gaussian_filter

ROOT = Path(__file__).resolve().parents[2]
WIP = ROOT / "hd_textures_wip"
# Swatch, albedo detail gain, height gain, roughness and metalness.
MATERIALS = {
    "paint": ("paint", .38, .025, 91, 0),
    "concrete": ("concrete", .65, .054, 216, 0),
    "steel": ("steel", .35, .023, 62, 252),
    "brass": ("steel", .27, .021, 73, 248),
    "cast": ("cast", .54, .034, 105, 248),
    "fabric": ("fabric", .52, .037, 208, 0),
    "vinyl": ("vinyl", .42, .017, 87, 0),
    "bark": ("bark", .75, .066, 226, 0),
    "rubber": ("rubber", .34, .03, 184, 0),
    "marking": ("concrete", .37, .029, 187, 0),
    "printed": ("paint", .04, .002, 94, 0),
    "cutout": ("fabric", .14, 0, 214, 0),
    "glass": ("vinyl", .04, 0, 23, 0),
    "ink": ("paint", 0, 0, 93, 0),
    "pipe": ("steel", .29, .022, 63, 252),
    "wheel": ("rubber", .31, .028, 180, 0),
    "water": ("vinyl", 0, 0, 20, 0),
    "flat": ("paint", 0, 0, 108, 0),
    "tread": ("rubber", .36, .032, 187, 0),
    "oxidized": ("rust", .64, .042, 182, 0),
    "foliage": ("foliage", .73, .024, 212, 0),
    "facade": ("concrete", .52, .037, 209, 0),
    "grass": ("grass", .72, .044, 217, 0),
    "asphalt": ("asphalt", .70, .047, 165, 0),
    "gravel": ("gravel", .69, .049, 218, 0),
    "rock": ("rock", .65, .06, 211, 0),
    "body": ("paint", .09, .009, 67, 0),
    "sign": ("paint", .18, .008, 102, 0),
    "reflection": ("vinyl", 0, 0, 25, 0),
}


def byte(values):
    return np.uint8(np.rint(np.clip(values, 0, 255)))


def join_terrain_edges(pixels, axes=(0, 1)):
    """Continue interior material across each wrap, feathering along an uneven contour."""
    for axis in axes:
        rows = np.swapaxes(pixels, 0, axis)
        length, width = rows.shape[:2]
        band = max(2, length // 12)
        along = np.arange(width, dtype=np.float32) / width
        reach = band * (.86 + .08 * np.sin(2 * np.pi * (3 * along + .2))
                        + .06 * np.sin(2 * np.pi * 7 * along))
        middle = length * 3 // 8
        for offset in range(-band, band):
            coverage = np.clip((reach - abs(offset)) / (.5 * band), 0, 1)
            coverage = coverage ** 2 * (3 - 2 * coverage)
            if rows.ndim == 3:
                coverage = coverage[:, None]
            row = rows[offset % length]
            blended = row * (1 - coverage) + rows[middle + offset] * coverage
            row[:] = np.rint(blended) if np.issubdtype(row.dtype, np.integer) else blended
    return pixels


def surface_detail(name, size, seed):
    width, height = size
    with Image.open(WIP / "remaster_materials" / (name + ".png")) as swatch:
        tile = np.asarray(swatch.convert("L").resize((min(512, width // 2), min(512, height // 2)),
                                                      Image.Resampling.LANCZOS), dtype=np.float32)
    # Mirrored repeats join with continuous height on both axes.
    tile = np.concatenate((tile, tile[:, ::-1]), axis=1)
    tile = np.concatenate((tile, tile[::-1]), axis=0)
    ys = (np.arange(height) + seed % tile.shape[0]) % tile.shape[0]
    xs = (np.arange(width) + seed // 65536 % tile.shape[1]) % tile.shape[1]
    detail = tile[np.ix_(ys, xs)]
    return detail - gaussian_filter(detail, 9, mode="wrap")


def reconstruct(original, size, wrap, preserve_rgb=False):
    pixels = np.array(original)
    transparent = pixels[:, :, 3] == 0
    if not preserve_rgb and transparent.any() and not transparent.all():
        nearest = distance_transform_edt(transparent, return_distances=False, return_indices=True)
        pixels[:, :, :3] = pixels[nearest[0], nearest[1], :3]
    rgb = pixels[:, :, :3]
    if not wrap:
        return np.array(Image.fromarray(rgb).resize(size, Image.Resampling.BICUBIC), dtype=np.float32)
    w, h = original.size
    # Scale a full border tile on each side to keep the original sampling phase.
    padded = np.pad(rgb, ((2, 2), (2, 2), (0, 0)), mode="wrap")
    im = Image.fromarray(padded).resize(size, Image.Resampling.BICUBIC, box=(2, 2, w + 2, h + 2))
    return np.array(im, dtype=np.float32)


def make_maps(entry, material):
    with Image.open(ROOT / entry["orig_png"]) as image:
        original = image.convert("RGBA")
    # The manifest can round up the short axis of a narrow strip. Scale both
    # axes together in DDS blocks so the original UV proportions survive.
    divisor = gcd(original.width, original.height)
    block_width = 4 * original.width // divisor
    block_height = 4 * original.height // divisor
    target_width, target_height = entry["recommended_size"]
    blocks = max(ceil(target_width / block_width), ceil(target_height / block_height))
    size = (blocks * block_width, blocks * block_height)
    wrap = entry["tileable_hint"]
    # Some Xbox materials store reflectivity or blending weights in alpha.
    # Keep the artwork beneath those masks, including pixels with zero weight.
    continuous_tile = material.endswith("+tile")
    material = material.removesuffix("+tile")
    preserve_rgb = material.endswith("+rgb") or material == "body"
    material = material.removesuffix("+rgb")
    base = reconstruct(original, size, wrap, preserve_rgb)
    alpha = original.getchannel("A").resize(size, Image.Resampling.NEAREST)
    swatch, gain, relief, rough, metal = MATERIALS[material]
    detail = surface_detail(swatch, size, int(entry["hash"], 16))
    light = base.mean(axis=2)
    mode = "wrap" if wrap else "nearest"
    height = detail * relief
    metal_map = np.full(light.shape, metal, dtype=np.uint8)
    if material == "sign":
        # Printed trackside boards retain wear and sheet joints between logos.
        # Keep the high-chroma ink smooth while restoring the weathered substrate.
        chroma = np.ptp(base, axis=2)
        ink = np.clip((chroma - 18) / 44, 0, 1)
        base += .62 * (base - gaussian_filter(base, (2.2, 2.2, 0), mode=mode))
        detail *= 1 - .8 * ink
        height = .008 * detail
        rough = rough + 24 * (1 - ink) - 18 * ink
    if material == "body":
        gloss = np.clip((58 - light) / 39, 0, 1)
        rough = rough - 32 * gloss
        height += .022 * (light - gaussian_filter(light, 4, mode=mode))
    if material in {"rock", "gravel"}:
        height += .055 * (light - gaussian_filter(light, 6, mode=mode))
    if material == "facade":
        # The inspected facade sheets have dark glazing set into lighter masonry.
        cutoff = min(88, np.percentile(light, 12) + 12)
        pane = np.clip((cutoff - light) / 24, 0, 1)
        detail *= 1 - .92 * pane
        height = relief * detail + .035 * (light - gaussian_filter(light, 4, mode=mode))
        rough = rough - 164 * pane
    if material == "tread":
        floor, block = np.percentile(light, [9, 81])
        raised = np.clip((light - floor) / max(block - floor, 1), 0, 1)
        height += 4.2 * raised
        rough = rough + 12 * (1 - raised)
    if material == "ink":
        # Recover solid ink inside broad printed strokes and retain blended color
        # along small lettering. The four most common inks cover these sign faces.
        palette = original.convert("RGB").quantize(colors=4, dither=Image.Dither.NONE)
        inks = np.asarray(palette.getpalette()[:12], np.float32).reshape(-1, 3)
        distance = np.stack([np.sum((base - ink) ** 2, axis=2) for ink in inks], axis=2)
        closest = np.argmin(distance, axis=2)
        ordered = np.partition(distance, 1, axis=2)
        confidence = (ordered[:, :, 1] - ordered[:, :, 0]) / (ordered[:, :, 1] + 1)
        # A small accent can be absent from the reduced palette. Retain its
        # original hue rather than pulling it toward an unrelated dominant ink.
        proximity = np.clip(1 - np.sqrt(ordered[:, :, 0]) / 45, 0, 1)
        weight = (np.clip(confidence * 1.7, 0, .97) * proximity)[:, :, None]
        base += weight * (inks[closest] - base)
    if material == "pipe":
        cavity = np.clip((23 - light) / 18, 0, 1)
        metal_map = byte(metal * (1 - cavity))
        rough = rough + 135 * cavity
        height += (1 - cavity) * 1.9
        detail *= 1 - cavity
    if material == "wheel":
        y, x = np.indices(light.shape, dtype=np.float32)
        radius = np.hypot((x + .5) / size[0] - .5, (y + .5) / size[1] - .5)
        rim = np.clip((.32 - radius) * 120, 0, 1)
        metal_map = byte(245 * rim)
        rough = rough - 112 * rim
        height += .052 * (light - gaussian_filter(light, 5, mode=mode))
    if material == "water":
        y, x = np.indices(light.shape, dtype=np.float32)
        u, v = x / size[0], y / size[1]
        phase = np.sin(2 * np.pi * (2*u + 3*v))
        waves = np.sin(2*np.pi*(6*u + 39*v) + 1.8*phase)
        waves += .45*np.sin(2*np.pi*(13*u - 64*v) + phase)
        base += (2.7 * waves)[:, :, None]
        height += 1.2 * waves
    if material in {"cast", "paint", "bark", "concrete", "brass", "steel"}:
        height += .048 * (light - gaussian_filter(light, 4, mode=mode))
    if material in {"fabric", "vinyl"}:
        height += .026 * (light - gaussian_filter(light, 12, mode=mode))
    if material == "printed":
        # Tighten the ink contour without moving the source's color transitions.
        base += .72 * (base - gaussian_filter(base, (2, 2, 0), mode=mode))
    if material == "glass":
        y, x = np.indices(light.shape, dtype=np.float32)
        flutes = np.cos(x * 2 * np.pi / (size[0] / 72)) * np.cos(y * 2 * np.pi / (size[1] / 48))
        lens = np.clip((light - 60) / 110, 0, 1)
        height += .42 * lens * flutes
        base += (3 * lens * flutes)[:, :, None]
    color = byte(base + (gain * detail)[:, :, None])
    roughness = byte(rough - min(gain, .24) * detail)
    if continuous_tile:
        join_terrain_edges(color)
        join_terrain_edges(roughness)
        join_terrain_edges(metal_map)
        join_terrain_edges(height)
    if wrap:
        dx = (np.roll(height, -1, 1) - np.roll(height, 1, 1)) * .5
        dy = (np.roll(height, -1, 0) - np.roll(height, 1, 0)) * .5
    else:
        dy, dx = np.gradient(height)
    length = np.sqrt(1 + dx * dx + dy * dy)
    normal = np.stack((-dx / length, -dy / length, 1 / length), axis=2)
    albedo = Image.fromarray(color).convert("RGBA")
    albedo.putalpha(alpha)
    maps = {
        "albedo": albedo,
        "normal": Image.fromarray(byte((normal + 1) * 127.5)),
        "roughness": Image.fromarray(roughness),
        "metalness": Image.fromarray(metal_map),
    }
    return original, maps


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sheet", type=Path, required=True)
    parser.add_argument("assignments", nargs="+", metavar="HASH=MATERIAL")
    args = parser.parse_args()
    manifest = json.loads((WIP / "all_originals/manifest.json").read_text(encoding="utf8"))
    entries = {e["hash"]: e for e in manifest["textures"] if e["status"] == "todo" and e["kind"] == "pbr_3d"}
    ledger = json.loads((WIP / "remaster_progress.json").read_text(encoding="utf8"))
    rows = (len(args.assignments) + 2) // 3
    sheet = Image.new("RGB", (3 * 480, rows * 105), "#444444")
    labels = ImageDraw.Draw(sheet)
    for i, assignment in enumerate(args.assignments):
        key, material = assignment.split("=")
        entry = entries[key]
        paths = {k: ROOT / v for k, v in entry["expected_outputs"].items()}
        if key in ledger or any(p.exists() for p in paths.values()):
            raise ValueError(f"{key} already has artwork")
        original, maps = make_maps(entry, material)
        x, y = i // rows * 480, i % rows * 105
        for col, (name, im) in enumerate([("original", original), *maps.items()]):
            if name in paths:
                paths[name].parent.mkdir(parents=True, exist_ok=True)
                im.save(paths[name])
            preview = im.convert("RGBA")
            preview.thumbnail((90, 80), Image.Resampling.LANCZOS)
            sheet.paste(preview, (x + col * 95, y), preview)
        labels.text((x, y + 81), entry["stem"].split("__")[0] + "  " + material)
    sheet.save(args.sheet)


if __name__ == "__main__":
    main()
