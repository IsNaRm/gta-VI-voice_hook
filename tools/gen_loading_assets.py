"""Generate loading_assets.h with pixel-exact BC7 delta runs, font glyph atlas, and per-screen bg RGB."""
import argparse
import json
import os
import struct
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont

ROOT_DIR = r"f:\Dubbing\GTA VI"
sys.path.insert(0, os.path.join(ROOT_DIR, "scripts"))
import loading_logo as ll  # noqa: E402
import ls_scene  # noqa: E402
import ls_tex  # noqa: E402

OUT_PATHS = [
    os.path.join(ROOT_DIR, r"tools\voice_hook\src\loading_assets.h"),
    os.path.join(ROOT_DIR, r"tools\voice_hook_pc\src\loading_assets.h"),
]

DECOY_W0, DECOY_H0 = 256, 32   # 64x8 BC7 blocks
GLYPH_W, GLYPH_H = 12, 24


def build_font_atlas() -> list[tuple[int, bytes]]:
    try:
        font = ImageFont.truetype("C:/Windows/Fonts/segoeuib.ttf", 18)
    except Exception:
        font = ImageFont.load_default()
    glyphs = []
    for code in range(0x20, 0x7F):
        ch = chr(code)
        img = Image.new("L", (GLYPH_W, GLYPH_H), 0)
        draw = ImageDraw.Draw(img)
        draw.text((0, 2), ch, font=font, fill=255)
        adv = int(round(draw.textlength(ch, font=font)))
        adv = max(2, min(GLYPH_W, adv))
        glyphs.append((adv, img.tobytes()))
    return glyphs


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--logo", default="tools/ps5_app/ui/vendor/assets/mgv-logo.png")
    ap.add_argument("--link", default="work/loading_logo/links.png")
    ap.add_argument("--corner", nargs="+", default=["tl"])
    ap.add_argument("--logo-width", type=float, default=0.095)
    ap.add_argument("--margin-x", type=float, default=0.025)
    ap.add_argument("--margin-y", type=float, default=0.05)
    ap.add_argument("--opacity", type=float, default=1.0)
    ap.add_argument("--shadow", type=float, default=0.35)
    ap.add_argument("--link-corner", nargs="+", default=["bl", "br"])
    ap.add_argument("--link-width", type=float, default=0.12)
    ap.add_argument("--link-margin-x", type=float, default=0.025)
    ap.add_argument("--link-margin-y", type=float, default=0.05)
    ap.add_argument("--xbox-src", default="D:/Games/GTA.6.Recomp-InsaneRamZes/Game/data.rpf")
    a = ap.parse_args()

    os.chdir(ROOT_DIR)
    survey = {r["dict"]: r for r in json.load(open("work/loading_logo/survey.json", encoding="utf-8"))}
    scenes = ls_scene.find_scene_files("work/ex/data/hb9ac000")
    rows = ll.xbox_rows("work/ex/data/index.tsv")

    marks = [
        {
            "tag": "logo",
            "img": ll.with_shadow(Image.open(a.logo).convert("RGBA"), a.shadow),
            "corners": a.corner,
            "width": a.logo_width,
            "mx": a.margin_x,
            "my": a.margin_y,
        }
    ]
    if a.link:
        marks.append(
            {
                "tag": "link",
                "img": ll.with_shadow(Image.open(a.link).convert("RGBA"), a.shadow),
                "corners": a.link_corner,
                "width": a.link_width,
                "mx": a.link_margin_x,
                "my": a.link_margin_y,
            }
        )

    decoy_dummy = Image.new("RGBA", (DECOY_W0, DECOY_H0), (0, 0, 0, 255))
    glyphs = build_font_atlas()

    all_blocks = bytearray()
    runs = []       # (byte_off, n_blocks)
    targets = []    # (name, w, h, alloc, first_run, num_runs, first_block, dm0, dm1, dbx, dby, dslot)
    total_blocks = 0
    decoy_bg_rgb_list = []

    with open(a.xbox_src, "rb") as fx:
        for row in rows:
            d = ll.load_xbox(fx, row)
            name = ll.dict_name(d["texs"])
            s = survey.get(name)
            if not s or not s["ps5_identical"] or name not in scenes:
                continue

            texmap = {t["name"]: t for t in d["texs"]}
            imgs = {
                n: ls_tex.read_mip(d["phys"], t, 0)[0]
                for n, t in texmap.items()
                if ls_tex.tiled_ok(t["w"], t["h"]) and t["fmt"] in ls_tex.FMT
            }
            lay = ls_scene.layers(scenes[name], {n: (t["w"], t["h"]) for n, t in texmap.items()})
            alphas = {n: im[..., 3] for n, im in imgs.items()}
            phys = bytearray(d["phys"])
            touched = []
            used_corners = set()
            skip = False

            for m in marks:
                host, R, chosen_c = None, None, None
                for corner in m["corners"]:
                    R = ll.stage_rect(m["img"], corner, m)
                    host, _ = ll.choose_host(lay, alphas, R, True)
                    if host:
                        chosen_c = corner
                        break
                if not host:
                    skip = True
                    break
                used_corners.add((m["tag"], chosen_c))
                t = texmap[host["tex"]]
                T0 = host["frames"][0]
                rect0 = ll.texel_rect(R, T0)
                lg = m["img"].transpose(Image.FLIP_LEFT_RIGHT) if T0["sx"] < 0 else m["img"]
                lg = lg.transpose(Image.FLIP_TOP_BOTTOM) if T0["sy"] < 0 else lg
                levels = []
                for lv in (0, 1):
                    w1, h1 = ls_tex.mip_dims(t, lv)
                    if ls_tex.tiled_ok(w1, h1) and t["fmt"] == 98:
                        ll.composite_mip(phys, t, lv, lg, rect0, a.opacity)
                        levels.append(lv)
                if 0 not in levels:
                    skip = True
                    break
                if t["name"] not in touched:
                    touched.append(t["name"])

            if skip:
                print(f"{name}: skipped", flush=True)
                continue

            decoy_info = {}
            br_my = 0.14 if ("link", "br") in used_corners else 0.035
            for d_corner, d_my in (("br", br_my), ("bl", 0.14 if ("link", "bl") in used_corners else 0.035), ("tr", 0.035)):
                dm = {"width": 0.105, "mx": 0.025, "my": d_my}
                dR = ll.stage_rect(decoy_dummy, d_corner, dm)
                dhost, _ = ll.choose_host(lay, alphas, dR, True)
                if not dhost:
                    continue
                dt = texmap[dhost["tex"]]
                dT0 = dhost["frames"][0]
                if dT0["sx"] <= 0 or dT0["sy"] <= 0:
                    continue
                if dt["fmt"] != 98 or not ls_tex.tiled_ok(dt["w"], dt["h"]):
                    continue
                if dt["w"] // 4 < 64 or dt["h"] // 4 < 8:
                    continue
                drect0 = ll.texel_rect(dR, dT0)
                bx0 = max(0, min((dt["w"] // 4) - 64, int(round(drect0[0] / 4.0)))) & ~1
                by0 = max(0, min((dt["h"] // 4) - 8, int(round(drect0[1] / 4.0)))) & ~1
                dm0 = ls_tex.mip_offset(dt, 0)
                dm1 = ls_tex.mip_offset(dt, 1) if ls_tex.tiled_ok(dt["w"] // 2, dt["h"] // 2) else 0xFFFFFFFF

                img0, _ = ls_tex.read_mip(bytes(phys), dt, 0)
                bg0 = img0[by0 * 4:(by0 + 8) * 4, bx0 * 4:(bx0 + 64) * 4]
                blk_rgb = bg0.reshape(8, 4, 64, 4, 4).mean(axis=(1, 3))[..., :3].round().astype(np.uint8)

                slot_idx = len(decoy_bg_rgb_list)
                decoy_bg_rgb_list.append(blk_rgb.tobytes())
                decoy_info[dt["name"]] = (dm0, dm1, bx0, by0, slot_idx)
                if dt["name"] not in touched:
                    touched.append(dt["name"])
                break

            for tn in touched:
                t = texmap[tn]
                a0 = t["dptr"]
                orig_blk = np.frombuffer(d["phys"], np.uint8, count=t["alloc"], offset=a0).reshape(-1, 16)
                new_blk = np.frombuffer(bytes(phys), np.uint8, count=t["alloc"], offset=a0).reshape(-1, 16)
                diff_idx = np.nonzero((orig_blk != new_blk).any(axis=1))[0]

                first_run = len(runs)
                first_block = total_blocks
                if len(diff_idx) > 0:
                    splits = np.where(np.diff(diff_idx) != 1)[0]
                    starts = np.concatenate(([0], splits + 1))
                    ends = np.concatenate((splits + 1, [len(diff_idx)]))
                    for s_i, e_i in zip(starts, ends):
                        b_start = int(diff_idx[s_i])
                        b_cnt = int(e_i - s_i)
                        runs.append((b_start * 16, b_cnt))
                        for bi in range(b_start, b_start + b_cnt):
                            all_blocks.extend(new_blk[bi].tobytes())
                        total_blocks += b_cnt

                dm0, dm1, dbx, dby, dslot = decoy_info.get(tn, (0xFFFFFFFF, 0xFFFFFFFF, 0, 0, -1))
                if len(diff_idx) > 0 or dslot >= 0:
                    targets.append((tn, t["w"], t["h"], t["alloc"], first_run, len(runs) - first_run, first_block, dm0, dm1, dbx, dby, dslot))

    decoy_count = len(decoy_bg_rgb_list)
    u64_count = len(all_blocks) // 8
    u64_vals = struct.unpack(f"<{u64_count}Q", all_blocks)

    lines = [
        "// Auto-generated by gen_loading_assets.py. Do not edit.",
        "#pragma once",
        "#include <stdint.h>",
        "",
        "struct LoadingPatchRun {",
        "    uint32_t byte_off;",
        "    uint16_t n_blocks;",
        "    uint16_t pad;",
        "};",
        "",
        "struct LoadingTarget {",
        "    const char *layer_name;",
        "    uint16_t w;",
        "    uint16_t h;",
        "    uint32_t alloc_size;",
        "    uint32_t first_run;",
        "    uint32_t num_runs;",
        "    uint32_t first_block;",
        "    uint32_t decoy_mip0_off;",
        "    uint32_t decoy_mip1_off;",
        "    uint16_t decoy_bx0;",
        "    uint16_t decoy_by0;",
        "    int16_t decoy_slot;",
        "    uint16_t pad;",
        "};",
        "",
        "struct DecoyGlyph {",
        "    uint8_t adv;",
        f"    uint8_t bmp[{GLYPH_W * GLYPH_H}];",
        "};",
        "",
        f"static const DecoyGlyph k_decoy_font[{len(glyphs)}] = {{",
    ]
    for adv, bmp in glyphs:
        b_str = ", ".join(f"0x{b:02x}" for b in bmp)
        lines.append(f"    {{{adv}u, {{{b_str}}}}},")
    lines.append("};")
    lines.append("")
    lines.append(f"static const uint8_t k_decoy_bg_rgb[{decoy_count}][{64 * 8 * 3}] = {{")
    for rgb_bytes in decoy_bg_rgb_list:
        lines.append("    {" + ", ".join(f"0x{b:02x}" for b in rgb_bytes) + "},")
    lines.append("};")
    lines.append("")
    lines.append(f"static const uint64_t k_patch_blocks_u64[{u64_count}] = {{")
    for i in range(0, u64_count, 8):
        chunk = u64_vals[i:i + 8]
        lines.append("    " + ", ".join(f"0x{v:016x}ULL" for v in chunk) + ",")
    lines.append("};")
    lines.append("")
    lines.append(f"static const LoadingPatchRun k_patch_runs[{len(runs)}] = {{")
    for off, cnt in runs:
        lines.append(f"    {{{off}u, {cnt}u, 0u}},")
    lines.append("};")
    lines.append("")
    lines.append(f"static const LoadingTarget k_loading_targets[{len(targets)}] = {{")
    for tn, w, h, alloc, fr, nr, fb, dm0, dm1, dbx, dby, dslot in targets:
        lines.append(f'    {{"{tn}", {w}u, {h}u, {alloc}u, {fr}u, {nr}u, {fb}u, {dm0}u, {dm1}u, {dbx}u, {dby}u, {dslot}, 0u}},')
    lines.append("};")
    lines.append(f"static const uint32_t k_loading_target_count = {len(targets)}u;")
    lines.append("")

    content = "\n".join(lines)
    for out_p in OUT_PATHS:
        with open(out_p, "w", encoding="utf-8") as f:
            f.write(content)

    print(
        f"Generated loading_assets.h: targets={len(targets)}, decoy_screens={decoy_count}, "
        f"runs={len(runs)}, blocks={total_blocks} ({len(all_blocks) / 1024.0:.1f} KB)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
