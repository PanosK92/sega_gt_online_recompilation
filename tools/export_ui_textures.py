"""Export a curated, high-impact set of Sega GT Online UI & Race HUD textures as
upright PNGs into hd_textures_wip/ui_originals/, with proper Xbox Morton
unswizzling for X8/RAW32 textures and seamless 640x480 stitching for multi-tile
full-screen backgrounds (Title Screen, Career Hub, Quick Battle).

Pending (not yet packed) upright PNGs are also copied flat into
hd_textures_wip/ui_batch_for_gpt/ and hd_textures_wip/ui_batch_for_gpt.zip.

Drop remade PNGs (keeping the exact filename) into hd_textures_wip/ui_hd/ and run:
    python source/tools/pack_hd_textures.py
"""
import io
import shutil
import struct
import sys
import zipfile
from pathlib import Path
import numpy as np
from PIL import Image


def fnv64(data: bytes) -> int:
    h = 0xCBF29CE484222325
    for b in data:
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def unswizzle_2d(buf: bytes, w: int, h: int, bpp: int = 4) -> bytes:
    arr = np.frombuffer(buf[: w * h * bpp], dtype=np.uint8).reshape(w * h, bpp)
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


def decode_xbox_dds(raw: bytes) -> tuple[Image.Image, int]:
    h, w = struct.unpack_from("<II", raw, 12)
    fourcc = raw[84:88]
    bpp = struct.unpack_from("<I", raw, 88)[0]
    if fourcc == b"DXT1":
        mip0_sz = ((w + 3) // 4) * ((h + 3) // 4) * 8
        mip0 = raw[128 : 128 + mip0_sz]
        im = Image.open(io.BytesIO(raw)).convert("RGBA")
    elif fourcc in (b"DXT3", b"DXT5"):
        mip0_sz = ((w + 3) // 4) * ((h + 3) // 4) * 16
        mip0 = raw[128 : 128 + mip0_sz]
        im = Image.open(io.BytesIO(raw)).convert("RGBA")
    elif bpp == 32:
        mip0_sz = w * h * 4
        mip0 = raw[128 : 128 + mip0_sz]
        lin = unswizzle_2d(mip0, w, h, 4)
        im = Image.frombytes("RGBA", (w, h), lin, "raw", "BGRA")
    elif bpp == 16:
        mip0_sz = w * h * 2
        mip0 = raw[128 : 128 + mip0_sz]
        im = Image.open(io.BytesIO(raw)).convert("RGBA")
    else:
        raise ValueError(f"Unsupported DDS format: fourcc={fourcc!r} bpp={bpp}")
    return im, fnv64(mip0)


def read_sprite_afs(iso_path: Path) -> dict[str, bytes]:
    with iso_path.open("rb") as f:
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
        sec, sz = files["afs/sprite.afs"]
        f.seek(xiso_base + sec * 2048)
        afs = f.read(sz)

    cnt = struct.unpack_from("<I", afs, 4)[0]
    dir_off, _ = struct.unpack_from("<II", afs, 8 + cnt * 8)
    archives: dict[str, bytes] = {}
    for i in range(cnt):
        eoff, esz = struct.unpack_from("<II", afs, 8 + i * 8)
        name = afs[dir_off + i * 48 : dir_off + i * 48 + 32].split(b"\x00", 1)[0].decode("ascii", "replace")
        if afs[eoff : eoff + 4] == b"PK\x03\x04":
            archives[name.lower()] = afs[eoff : eoff + esz]
    return archives


def load_zip_dds(zip_bytes: bytes) -> dict[str, bytes]:
    out: dict[str, bytes] = {}
    with zipfile.ZipFile(io.BytesIO(zip_bytes)) as zf:
        for info in zf.infolist():
            if info.filename.lower().endswith(".dds"):
                out[Path(info.filename).name.lower()] = zf.read(info)
    return out


# Curated high-impact UI & HUD textures (excludes font-rasterized ASCII/text glyphs already handled at 4x natively)
CURATED_SINGLE: dict[str, list[tuple[str, set[str]]]] = {
    "01_title_screen": [
        ("pic_spr_title00.zip", {
            "spr_title00.dds",
            "spr_press00.dds",
            "tai_newgame.dds",
            "tai_loadgame.dds",
        }),
    ],
    "02_buttons_and_menus": [
        ("pic_spr_startmenu.zip", {
            "ope_ita_yes.dds",
            "ope_ma_ita_01.dds",
            "ope_newgame.dds",
            "ope_loadgame.dds",
        }),
        ("pic_spr_mainmenu.zip", {
            "new_ma_back_1.dds",
            "new_ma_back_2.dds",
            "new_ma_gtlogo.dds",
            "mai_taia.dds",
            "new_cm_key.dds",
            "new_ma_pu_seg.dds",
            "new_ma_pu_chr.dds",
            "new_ma_pu_qui.dds",
            "new_ma_pu_tim.dds",
            "new_ma_pu_onl.dds",
            "new_ma_pu_opti.dds",
            "new_ma_pu_save.dds",
            "new_ma_pu_stadio.dds",
            "new_ma_pu_gat.dds",
            "new_ma_pu_gtg.dds",
            "seg_opti.dds",
            "seg_opti_yes.dds",
            "seg_save.dds",
            "seg_save_yes.dds",
        }),
        ("pic_spr_menucommon.zip", {
            # Xbox controller button icons & arrows (main + car/course select glass icons)
            "new_setu_bota_a.dds",
            "new_setu_bota_b.dds",
            "new_setu_bota_x.dds",
            "new_setu_bota_y.dds",
            "new_setu_bota_l.dds",
            "new_setu_bota_r.dds",
            "new_setu_bota_back.dds",
            "new_setu_bota_start.dds",
            "new_setu_bota_kuro.dds",
            "new_setu_bota_siro.dds",
            "new_setu_tate.dds",
            "new_setu_yoko.dds",
            "a_cs_setu_bot_a.dds",
            "a_cs_setu_bot_b.dds",
            "a_cs_setu_bot_x.dds",
            "a_cs_setu_bot_y.dds",
            "a_cs_setu_bot_kuro.dds",
            "a_cs_setu_bot_siro.dds",
            "a_cs_setu_ya_tate.dds",
            "a_cs_setu_ya_yoko.dds",
            "new_all_yaji_ao.dds",
            "new_all_yaji_ao_s.dds",
            "new_all_yaji_kiro.dds",
            "new_all_yaji_kiro_s.dds",
            # Universal menu chrome, dialog boxes, buttons, logos, license badges
            "new_gtlogo.dds",
            "eki1.dds",
            "eki2.dds",
            "new_sutei_ita.dds",
            "new_sutei_ita_new.dds",
            "new_sutei_ita_use.dds",
            "menucommon_belt_tate.dds",
            "menucommon_ita_01.dds",
            "menucommon_ita_s_01.dds",
            "menucommon_ita_s_yes.dds",
            "menucommon_money_itax8.dds",
            "menucommon_ji_exit.dds",
            "eki_ji_waku.dds",
            "eki_ji_waku_exit.dds",
            "eki_ji_waku_retry.dds",
            "eki_ji_waku_replay.dds",
            "tm_lic_a.dds",
            "tm_lic_b.dds",
            "tm_lic_c.dds",
            "tm_lic_s.dds",
            "tm_lic_ss.dds",
            "tm_lic_no.dds",
        }),
        ("pic_spr_menucommon_e.zip", {
            "eki_ji_waku_ok.dds",
            "eki_ji_waku_yes.dds",
            "eki_ji_waku_no.dds",
            "eki_ji_waku_cancel.dds",
        }),
        ("pic_spr_pause.zip", {
            "pse_cancel.dds",
            "pse_cancel_actv.dds",
            "pse_exit.dds",
            "pse_exit_actv.dds",
            "pse_retry.dds",
            "pse_retry_actv.dds",
            "pse_replay.dds",
            "pse_replay_actv.dds",
            "pse_save_replay.dds",
            "pse_save_replay_actv.dds",
            "spr_pse_save_ghost.dds",
            "spr_pse_save_ghost_actv.dds",
        }),
    ],
    "03_race_hud": [
        # Tachometer dials (all 11 RPM redline dials + front/rear + nitro)
        ("pic_spr_meter.zip", {
            "spr_meter_frontrear.dds",
            "spr_meter_nitro.dds",
            "spr_meter_off4500.dds",
            "spr_meter_off5000.dds",
            "spr_meter_off5500.dds",
            "spr_meter_off6000.dds",
            "spr_meter_off6500.dds",
            "spr_meter_off7000.dds",
            "spr_meter_off7500.dds",
            "spr_meter_off8000.dds",
            "spr_meter_off8500.dds",
            "spr_meter_off9000.dds",
            "spr_meter_off10000.dds",
        }),
        # Complete in-race driving HUD: needle, speedo, units, AT/MT/TCS/SCS, LAP/TIME labels,
        # extra gauges (boost/vacuum/water/oil), NOS, mirror frame, FINISH, dashboard warnings
        ("pic_spr_racecommon.zip", {
            "spr_meter_hari.dds",
            "spr_speed_dodai2.dds",
            "spr_speed_kmh2.dds",
            "spr_speed_mph2.dds",
            "spr_mtat_dodai.dds",
            "spr_mtat_at.dds",
            "spr_mtat_mt.dds",
            "spr_meter_tcs.dds",
            "spr_meter_sgs.dds",
            "spr_hyo_backc0.dds",
            "spr_hyo_lap.dds",
            "spr_hyo_laptime.dds",
            "spr_hyo_bestlap.dds",
            "spr_hyo_totaltime.dds",
            "spr_hyo_record.dds",
            "spr_hyo_slash.dds",
            "spr_hyo_ju_st.dds",
            "spr_hyo_ju_nd.dds",
            "spr_hyo_ju_rd.dds",
            "spr_hyo_ju_th.dds",
            "spr_tuikameter_boost64.dds",
            "spr_tuikameter_boost32.dds",
            "spr_tuikameter_bcoom64.dds",
            "spr_tuikameter_bcoom32.dds",
            "spr_tuikameter_suion64.dds",
            "spr_tuikameter_suion32.dds",
            "spr_tuikameter_yuatu64.dds",
            "spr_tuikameter_yuatu32.dds",
            "spr_tuikameter_hari_m.dds",
            "spr_tuikameter_hari_s.dds",
            "nitiro.dds",
            "g_backmira.dds",
            "g_backmira_s.dds",
            "g_fini_f.dds",
            "g_fini_i.dds",
            "g_fini_n.dds",
            "g_fini_s.dds",
            "g_fini_h.dds",
            "keioku_abs.dds",
            "keioku_batteri.dds",
            "keioku_belt.dds",
            "keioku_breake.dds",
            "keioku_engin.dds",
            "keioku_filter.dds",
            "keioku_gasorin.dds",
            "keioku_handoor.dds",
            "keioku_mafura.dds",
            "keioku_oil.dds",
            "keioku_suion.dds",
            "keikoku_cracchi.dds",
        }),
        ("pic_spr_game01.zip", {
            "g_finish.dds",
        }),
        # Race results / grid number badges & ranking header
        ("pic_spr_game03.zip", {
            "g_ze_1.dds",
            "g_ze_2.dds",
            "g_ze_3.dds",
            "g_ze_4.dds",
            "g_ze_5.dds",
            "g_ze_6.dds",
            "g_ze_back.dds",
            "g_ze_back_hikari.dds",
            "ri_ranking.dds",
            "ri_back_waku.dds",
            "ri_sam_waku.dds",
        }),
        # Official/Event race damage bar, broken part icons, WIN!!/LOSE...
        ("pic_spr_officialrace.zip", {
            "off_gage_back.dds",
            "new_off_pa_blake.dds",
            "new_off_pa_cooler.dds",
            "new_off_pa_muffler.dds",
            "new_off_pa_sus.dds",
            "new_off_pa_tire.dds",
            "new_off_pa_turbine.dds",
            "eve_ji_win.dds",
            "eve_ji_los.dds",
        }),
        # License test HUD labels & penalty badge
        ("pic_spr_licenserace.zip", {
            "lic_hyo_limit.dds",
            "spr_hyo_timelimit.dds",
            "lic_keiko_back.dds",
            "lic_keiko_biku.dds",
        }),
    ],
    "04_career_garage_and_shops": [
        # SEGA GT 2002 Career Hub chrome & headers
        ("pic_spr_segagt01.zip", {
            "seg_ji.dds",
            "new_seg_eki_long.dds",
            "new_segt_news.dds",
            "seg_mo_car.dds",
            "seg_mo_eve.dds",
            "seg_mo_my.dds",
            "seg_mo_off.dds",
            "seg_mo_par.dds",
            "seg_mo_waku.dds",
            "seg_mo_back.dds",
        }),
        # My Garage cards, icon buttons, tuning menu buttons
        ("pic_spr_mygarage01.zip", {
            "new_mg_ita.dds",
            "new_mg_eki.dds",
            "new_my_pu.dds",
            "new_my_pu_yes.dds",
            "new_my_pu_cha.dds",
            "new_my_pu_par.dds",
            "new_my_pu_pur.dds",
            "new_my_pu_rep.dds",
            "my_ai_gar.dds",
            "my_ai_tes.dds",
        }),
        ("pic_spr_garage.zip", {
            "ga_ita_80.dds",
            "ga_ita_80_yes.dds",
            "ga_ita_yes.dds",
        }),
        # Car Shop / Showroom / Car Select / Car Status spec sheets, class badges, brushed buttons
        ("pic_spr_carshop.zip", {
            "shop_seino_moto.dds",
            "shop_tra_seno_ue.dds",
            "shop_cana_waku.dds",
            "shop_iro_back.dds",
            "shop_iro_sikaku_m.dds",
            "shop_cam_yaji.dds",
            "shop_cm_key.dds",
        }),
        ("pic_spr_carselect.zip", {
            "cs_class_s.dds",
            "cs_class_a.dds",
            "cs_class_b.dds",
            "cs_class_c.dds",
            "cs_class_d.dds",
            "cs_class_e.dds",
            "cs_class_f.dds",
            "cs_class_g.dds",
            "a_cou_riv_back.dds",
            "new_cm_iro_m.dds",
            "new_cm_iro_s.dds",
            "new_cm_kaso1.dds",
            "new_cm_kaso2.dds",
            "new_cm_ita.dds",
            "new_cm_ita_yes.dds",
        }),
        ("pic_spr_carstatus.zip", {
            "carstat_seno_ue.dds",
            "carstat_cho_back.dds",
        }),
        # Quick Battle icons & highlight bar
        ("pic_spr_quickbattle.zip", {
            "new_nan_ico.dds",
            "new_nan_ico_yes.dds",
            "new_nan_ico_sin.dds",
            "new_nan_ico_dua.dds",
            "new_nan_ico_tri.dds",
            "new_nan_ico_for.dds",
            "new_nan_ico_cpu.dds",
            "new_qui_push.dds",
        }),
    ],
    "05_course_logos_and_makers": [
        # Course Select track logos & panel
        ("pic_spr_courseselect.zip", {
            "new_co_random.dds",
            "new_co_reverse.dds",
            "new_co_ro_blu.dds",
            "new_co_ro_bri.dds",
            "new_co_ro_buf.dds",
            "new_co_ro_bur.dds",
            "new_co_ro_des.dds",
            "new_co_ro_eas.dds",
            "new_co_ro_fal.dds",
            "new_co_ro_fal_re.dds",
            "new_co_ro_gre.dds",
            "new_co_ro_gym.dds",
            "new_co_ro_iro.dds",
            "new_co_ro_sta.dds",
            "new_co_ro_sun.dds",
            "new_co_ro_testcourse.dds",
            "new_co_ro_tor.dds",
            "new_co_ro_tur.dds",
            "new_co_ro_white.dds",
            "new_co_ro_wil.dds",
            "new_cs_ita.dds",
        }),
        # All 30 Car Manufacturer emblem badges
        ("pic_spr_maker.zip", {
            "new_cm_en_acu.dds",
            "new_cm_en_alf.dds",
            "new_cm_en_aud.dds",
            "new_cm_en_aut.dds",
            "new_cm_en_bug.dds",
            "new_cm_en_cat.dds",
            "new_cm_en_che.dds",
            "new_cm_en_det.dds",
            "new_cm_en_dod.dds",
            "new_cm_en_dome.dds",
            "new_cm_en_fia.dds",
            "new_cm_en_for.dds",
            "new_cm_en_hon.dds",
            "new_cm_en_jag.dds",
            "new_cm_en_jio.dds",
            "new_cm_en_lex.dds",
            "new_cm_en_lot.dds",
            "new_cm_en_maz.dds",
            "new_cm_en_mer.dds",
            "new_cm_en_mit.dds",
            "new_cm_en_nis.dds",
            "new_cm_en_ope.dds",
            "new_cm_en_peu.dds",
            "new_cm_en_ply.dds",
            "new_cm_en_pon.dds",
            "new_cm_en_ren.dds",
            "new_cm_en_sub.dds",
            "new_cm_en_suz.dds",
            "new_cm_en_toy.dds",
            "new_cm_en_vem.dds",
        }),
    ],
}


def export_stitched_bg(zip_bytes: bytes, tile_names: list[str], out_png: Path) -> list[str]:
    dds_map = load_zip_dds(zip_bytes)
    tiles = []
    for name in tile_names:
        im, h = decode_xbox_dds(dds_map[name.lower()])
        tiles.append((name, im, h))
    # Flip each tile vertically (Xbox sprite UV flip) and stitch into upright 640x512 -> crop 640x480
    t1 = tiles[0][1].transpose(Image.Transpose.FLIP_TOP_BOTTOM)
    t2 = tiles[1][1].transpose(Image.Transpose.FLIP_TOP_BOTTOM)
    t3 = tiles[2][1].transpose(Image.Transpose.FLIP_TOP_BOTTOM)
    t4 = tiles[3][1].transpose(Image.Transpose.FLIP_TOP_BOTTOM)
    canvas = Image.new("RGBA", (640, 512), (0, 0, 0, 0))
    canvas.paste(t1, (0, 0))
    canvas.paste(t2, (128, 0))
    canvas.paste(t3, (0, 256))
    canvas.paste(t4, (128, 256))
    visible = canvas.crop((0, 0, 640, 480))
    visible.save(out_png)

    # Round-trip self-test on visible 480 rows
    rebuilt = Image.new("RGBA", (640, 512), (0, 0, 0, 0))
    rebuilt.paste(visible, (0, 0))
    boxes = [(0, 0, 128, 256), (128, 0, 640, 256), (0, 256, 128, 512), (128, 256, 640, 512)]
    max_err = 0
    for (name, orig_im, h), box in zip(tiles, boxes):
        re_tile = rebuilt.crop(box).transpose(Image.Transpose.FLIP_TOP_BOTTOM)
        # Only compare rows inside visible 480px (bottom 32px of tiles 3 & 4 are off-screen padding)
        if box[1] == 256:
            a = np.asarray(orig_im, dtype=np.int16)[32:, :, :]
            b = np.asarray(re_tile, dtype=np.int16)[32:, :, :]
        else:
            a = np.asarray(orig_im, dtype=np.int16)
            b = np.asarray(re_tile, dtype=np.int16)
        max_err = max(max_err, int(np.abs(a - b).max()))
    print(f"Exported stitched {out_png.name} (640x480, visible round-trip max pixel error = {max_err})")
    return [f"{h:016x}" for _, _, h in tiles]


def load_already_packed_hashes(root: Path) -> set[str]:
    idx = root / "binaries" / "textures" / "index.txt"
    packed: set[str] = set()
    if idx.is_file():
        for line in idx.read_text(encoding="utf-8").splitlines():
            line = line.strip()
            if not line or line.startswith("#") or line.startswith(";"):
                continue
            parts = line.split()
            if len(parts) >= 2:
                packed.add(parts[0].lower())
    return packed


def main() -> int:
    root = Path(__file__).resolve().parents[2]
    iso_path = root / "source" / "original" / "sega_gt_online_eu.iso"
    out_root = root / "hd_textures_wip" / "ui_originals"

    if out_root.exists():
        shutil.rmtree(out_root)
    out_root.mkdir(parents=True, exist_ok=True)

    archives = read_sprite_afs(iso_path)
    already_packed = load_already_packed_hashes(root)

    batch_dir = root / "hd_textures_wip" / "ui_batch_for_gpt"
    if batch_dir.exists():
        shutil.rmtree(batch_dir)
    batch_dir.mkdir(parents=True, exist_ok=True)
    batch_zip_path = root / "hd_textures_wip" / "ui_batch_for_gpt.zip"
    batch_files: list[Path] = []

    # 1. Stitched upright full-screen 640x480 backgrounds (auto-sliced back into 4 tiles by pack_hd_textures.py)
    stitched_specs = [
        ("01_title_screen", "pic_spr_title_us_wide.zip",
         ["spr_titleback01x8_uw.dds", "spr_titleback02x8_uw.dds", "spr_titleback03x8_uw.dds", "spr_titleback04x8_uw.dds"],
         "title_background_widescreen_640x480.png"),
        ("01_title_screen", "pic_spr_title_us.zip",
         ["spr_titleback01x8_u.dds", "spr_titleback02x8_u.dds", "spr_titleback03x8_u.dds", "spr_titleback04x8_u.dds"],
         "title_background_4x3_640x480.png"),
        ("04_career_garage_and_shops", "pic_spr_segagt01.zip",
         ["new_segt_back1.dds", "new_segt_back2.dds", "new_segt_back3.dds", "new_segt_back4.dds"],
         "career_hub_background_640x480.png"),
        ("04_career_garage_and_shops", "pic_spr_quickbattle.zip",
         ["new_qui_back1.dds", "new_qui_back2.dds", "new_qui_back3.dds", "new_qui_back4.dds"],
         "quick_battle_background_640x480.png"),
    ]
    total = 0
    for folder, zip_name, tile_names, out_name in stitched_specs:
        dst_dir = out_root / folder
        dst_dir.mkdir(parents=True, exist_ok=True)
        out_png = dst_dir / out_name
        tile_hashes = export_stitched_bg(archives[zip_name], tile_names, out_png)
        total += 1
        if not all(h in already_packed for h in tile_hashes):
            flat_copy = batch_dir / out_name
            shutil.copy2(out_png, flat_copy)
            batch_files.append(flat_copy)

    # 2. Curated single-texture UI & HUD sprites (flipped upright as <stem>__<hash>__up.png)
    seen_hashes: set[str] = set()
    for folder, entries in CURATED_SINGLE.items():
        dst_dir = out_root / folder
        dst_dir.mkdir(parents=True, exist_ok=True)
        folder_count = 0
        for zip_name, wanted in entries:
            dds_map = load_zip_dds(archives[zip_name])
            for dds_name in sorted(wanted):
                if dds_name not in dds_map:
                    print(f"  WARN: {dds_name} not found in {zip_name}")
                    continue
                im, h = decode_xbox_dds(dds_map[dds_name])
                hex_h = f"{h:016x}"
                if hex_h in seen_hashes:
                    continue
                seen_hashes.add(hex_h)
                im_up = im.transpose(Image.Transpose.FLIP_TOP_BOTTOM)
                stem = Path(dds_name).stem
                out_png = dst_dir / f"{stem}__{hex_h}__up.png"
                im_up.save(out_png)
                if hex_h not in already_packed:
                    flat_copy = batch_dir / out_png.name
                    im_up.save(flat_copy)
                    batch_files.append(flat_copy)
                folder_count += 1
                total += 1
        print(f"  {folder}: {folder_count} single sprites exported (upright)")

    with zipfile.ZipFile(batch_zip_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for p in sorted(batch_files):
            zf.write(p, arcname=p.name)

    print(f"Done: {total} curated upright UI/HUD textures exported to {out_root}")
    print(f"Pending upscale batch: {len(batch_files)} upright PNGs in {batch_dir} and {batch_zip_path.name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
