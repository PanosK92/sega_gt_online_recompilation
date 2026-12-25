"""Export curated high-impact 3D PBR original textures (roads, roadside grass,
curbs, gravel, snowbanks, My Garage, and shared car parts) into
hd_textures_wip/originals/ as raw-orientation RGBA PNGs.

Existing 01_..10_ starter originals are preserved untouched; new 11_..59_
textures are exported with their exact runtime FNV-64 mip0 hash in the stem.

Drop matching generated PBR maps (<stem>_albedo.png, <stem>_normal.png,
<stem>_roughness.png, <stem>_metalness.png) into hd_textures_wip/PBR/ and run:
    python source/tools/pack_hd_textures.py
"""
import io
import struct
import sys
import zipfile
from pathlib import Path
from PIL import Image, ImageDraw


def fnv64(data: bytes) -> int:
    h = 0xCBF29CE484222325
    for b in data:
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


# Curated high-impact 3D PBR textures missing from the 01..10 starter set:
# stem_prefix -> (afs_rel_path, dds_filename, short_preview_label)
NEW_PBR_SOURCES: list[tuple[str, str, str, str]] = [
    # --- Missing Road Types across ALL 20 courses ---
    ("11_road_circuit_edge",      "afs/course10.afs",  "c10_romen01_m.dds",     "c10-12 road edge"),
    ("12_road_circuit_alt",       "afs/course10.afs",  "c10_romen02_2_m.dds",   "c10-12 road alt"),
    ("13_road_circuit_centerline","afs/course10.afs",  "c10_romen02_3_m.dds",   "c10-12 centerline"),
    ("14_road_circuit_weathered", "afs/course10.afs",  "c10_romen04_m.dds",     "c10-12 weathered"),
    ("15_road_circuit_pit",       "afs/course10.afs",  "c10_pit_romen_m.dds",   "c10-12 pit lane"),
    ("16_road_city_yellowline",   "afs/course04.afs",  "road_02_m.dds",         "c04-06 yellowline"),
    ("17_road_city_center",       "afs/course04.afs",  "road_03_m.dds",         "c04-06 city mid"),
    ("18_road_city_dashed",       "afs/course04.afs",  "road_04_m.dds",         "c04-06 dashed"),
    ("19_road_city_sidewalk",     "afs/course06.afs",  "hodou_top01_m.dds",     "c04-06 sidewalk"),
    ("20_road_oval_banked",       "afs/course02.afs",  "c02_ovl_romen0_m.dds",  "c02/13r oval curb"),
    ("21_road_oval_speedway",     "afs/course13.afs",  "ame_romen_j0_m.dds",    "c13/13r speedway"),
    ("22_road_forest_brown",      "afs/course18.afs",  "nur_romen00_m.dds",     "c07/18 forest rd"),
    ("23_road_forest_highway",    "afs/course08.afs",  "nur_romen01_m.dds",     "c08/09 forest rd"),
    ("24_road_forest_dark",       "afs/course18.afs",  "nur_romen01_m.dds",     "c18 dark tarmac"),
    ("25_road_autumn_valley",     "afs/course14.afs",  "c14r_romen00_m.dds",    "c14-15 autumn rd"),
    ("26_road_snow_wet",          "afs/course16.afs",  "cs16_rd01a_m.dds",      "c16 wet snow rd"),
    ("27_road_snow_slush",        "afs/course16.afs",  "cs16_rd03a_m.dds",      "c16 slushy rd"),
    ("28_road_snow_packed",       "afs/course16.afs",  "cs16_rd05a_m.dds",      "c16 packed snow"),
    ("29_road_airfield",          "afs/course17.afs",  "road_01_m.dds",         "c17 airfield rd"),
    ("30_road_canyon_main",       "afs/course19.afs",  "cs19_romen01_m.dds",    "c19 canyon rd"),
    ("31_road_canyon_concrete",   "afs/course19.afs",  "cs19_romen02_m.dds",    "c19 concrete rd"),
    ("32_road_canyon_stripe",     "afs/course19.afs",  "cs19_romen04_m.dds",    "c19 orange edge"),
    ("33_road_coastal_main",      "afs/course20.afs",  "cs20_y_romen02_m.dds",  "c20 coastal rd"),
    ("34_road_coastal_alt",       "afs/course20.afs",  "c20_romen01_m.dds",     "c20 aggregate rd"),

    # --- Missing Roadside Grass, Shoulders, Curbs, Gravel & Snowbanks ---
    ("35_grass_city_verge",       "afs/course04.afs",  "amb_siba02_m.dds",      "c04-06 grass 02"),
    ("36_grass_city_turf",        "afs/course04.afs",  "amb_siba01_m.dds",      "c04-06 grass 01"),
    ("37_grass_circuit_main",     "afs/course10.afs",  "tdc_kusa_00.dds",       "c10-12/17 grass"),
    ("38_grass_circuit_patchy",   "afs/course10.afs",  "tdc_kusa_03.dds",       "c10-12 patchy"),
    ("39_grass_circuit_shoulder", "afs/course10.afs",  "c10_rokata07_m.dds",    "c10-12 verge"),
    ("40_grass_oval_verge",       "afs/course02.afs",  "ame_rokatashiba1_m.dds","c02/13r verge"),
    ("41_grass_oval_field",       "afs/course13.afs",  "c02_ovl_allshiba1_m.dds","c13 infield grass"),
    ("42_grass_forest_lush",      "afs/course09.afs",  "c09r_shiba1_m.dds",     "c08r/09 grass"),
    ("43_grass_forest_bank",      "afs/course08.afs",  "c08_dote10_m.dds",      "c07-08/18 bank"),
    ("44_grass_forest_mossy",     "afs/course08.afs",  "c08_siba12_m.dds",      "c07-08/18 mossy"),
    ("45_gravel_trap_forest",     "afs/course09.afs",  "c09r_suna_m.dds",       "c08r/09 gravel"),
    ("46_grass_autumn_dry",       "afs/course14.afs",  "c14_siba1_m.dds",       "c14/15 dry grass"),
    ("47_curb_autumn_yellow",     "afs/course14.afs",  "c14_enseki0_m.dds",     "c14/15 yellow curb"),
    ("48_snow_roadside_edge",     "afs/course16.afs",  "cs16_rdsd03a_m.dds",    "c16 snowbank"),
    ("49_snow_shoulder_slush",    "afs/course16.afs",  "cs16_rokata02a_m.dds",  "c16 snow verge"),
    ("50_grass_canyon_sand",      "afs/course19.afs",  "cs19_sunasiba14_m.dds", "c19 sand+grass"),
    ("51_grass_coastal_main",     "afs/course20.afs",  "c20_shiba6_m.dds",      "c20 grass bank"),
    ("52_grass_coastal_turf",     "afs/course20.afs",  "c20_shiba2_m.dds",      "c20 light grass"),
    ("53_gravel_coastal_sand",    "afs/course20.afs",  "cs20_y_suna01_m.dds",   "c20 gravel trap"),

    # --- My Garage & Shared Car Surfaces ---
    ("54_garage_floor_checker",   "afs/garage_01a.afs","gs2_yuka.dds",          "garage floor"),
    ("55_garage_outside_road",    "afs/garage_01a.afs","gs_jimen_02a.dds",      "garage drive rd"),
    ("56_garage_wall_wood",       "afs/garage_01a.afs","gs_kabe_03a.dds",       "garage wood wall"),
    ("57_garage_wall_exterior",   "afs/garage_01a.afs","gs2_sotokabe.dds",      "garage exterior"),
    ("58_garage_grass",           "afs/garage_01a.afs","gs2_shibahu_01a.dds",   "garage lawn"),
    ("59_car_brake_disc_shared",  "afs/hon_civic01.afs","b_disk01a.dds",        "brake disc (8+)"),
]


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


def dds_mip0_hash(raw: bytes) -> int:
    hh, ww = struct.unpack_from("<II", raw, 12)
    fourcc = raw[84:88]
    bpp = struct.unpack_from("<I", raw, 88)[0]
    if fourcc == b"DXT1":
        mip0_sz = ((ww + 3) // 4) * ((hh + 3) // 4) * 8
    elif fourcc in (b"DXT3", b"DXT5"):
        mip0_sz = ((ww + 3) // 4) * ((hh + 3) // 4) * 16
    else:
        mip0_sz = ww * hh * (bpp // 8)
    return fnv64(raw[128 : 128 + mip0_sz])


def main() -> int:
    root = Path(__file__).resolve().parents[2]
    iso_path = root / "source" / "original" / "sega_gt_online_eu.iso"
    out_dir = root / "hd_textures_wip" / "originals"
    out_dir.mkdir(parents=True, exist_ok=True)

    f, xiso_base, files = read_iso_files(iso_path)

    # Group requests by AFS archive so each archive is read once
    by_afs: dict[str, list[tuple[str, str, str]]] = {}
    for prefix, afs_rel, dds_name, label in NEW_PBR_SOURCES:
        by_afs.setdefault(afs_rel.lower(), []).append((prefix, dds_name.lower(), label))

    exported: dict[str, tuple[Image.Image, str, str]] = {}
    for afs_rel, wanted in by_afs.items():
        sec, sz = files[afs_rel]
        f.seek(xiso_base + sec * 2048)
        afs = f.read(sz)
        cnt = struct.unpack_from("<I", afs, 4)[0]
        dds_blobs: dict[str, bytes] = {}
        for i in range(cnt):
            eoff, esz = struct.unpack_from("<II", afs, 8 + i * 8)
            if afs[eoff : eoff + 4] != b"PK\x03\x04":
                continue
            with zipfile.ZipFile(io.BytesIO(afs[eoff : eoff + esz])) as zf:
                for info in zf.infolist():
                    if info.filename.lower().endswith(".dds"):
                        bn = Path(info.filename).name.lower()
                        if bn not in dds_blobs:
                            dds_blobs[bn] = zf.read(info)

        for prefix, dds_name, label in wanted:
            if dds_name not in dds_blobs:
                print(f"  WARN: {dds_name} not found in {afs_rel}")
                continue
            raw = dds_blobs[dds_name]
            h = dds_mip0_hash(raw)
            im = Image.open(io.BytesIO(raw)).convert("RGBA")
            out_png = out_dir / f"{prefix}__{h:016x}.png"
            im.save(out_png)
            exported[prefix] = (im, f"{h:016x}", label)
            print(f"Exported {out_png.name} ({im.width}x{im.height})")

    f.close()

    # Build a clean visual contact sheet for the new 11..59 PBR originals
    ordered = [p for p, _, _, _ in NEW_PBR_SOURCES if p in exported]
    cols = 7
    cell = 152
    rows = (len(ordered) + cols - 1) // cols
    sheet = Image.new("RGB", (cols * cell, rows * (cell + 26)), (20, 22, 26))
    draw = ImageDraw.Draw(sheet)
    for idx, prefix in enumerate(ordered):
        im, hex_h, label = exported[prefix]
        r, c = divmod(idx, cols)
        x, y = c * cell, r * (cell + 26)
        thumb = im.convert("RGB").resize((cell - 8, cell - 8), Image.Resampling.LANCZOS)
        sheet.paste(thumb, (x + 4, y + 4))
        num = prefix.split("_", 1)[0]
        draw.text((x + 4, y + cell), f"{num} {label}", fill=(235, 238, 245))
    preview_path = root / "hd_textures_wip" / "originals_new_preview.png"
    sheet.save(preview_path)
    print(f"Done: exported {len(exported)} new PBR originals to {out_dir} and preview to {preview_path.name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
