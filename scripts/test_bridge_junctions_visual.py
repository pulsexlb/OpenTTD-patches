#!/usr/bin/env python3
"""Automated visual verification runner for mid-bridge rail junctions.

Runs build-gui/openttd headlessly with -v null:blitter=32bpp-optimized,
captures real OpenGFX PNG screenshots, sprite bounding-box wireframes,
ground-vs-deck hover highlights at the exact same screen pixel, and
crossover train motion frames (stitched into GIF via ffmpeg).
"""
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path


def read_png_rgb(path: Path):
    data = path.read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n", f"Not a PNG: {path}"
    pos = 8
    width = height = bit_depth = color_type = None
    idat = bytearray()
    while pos < len(data):
        length = struct.unpack(">I", data[pos:pos + 4])[0]
        ctype = data[pos + 4:pos + 8]
        chunk = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if ctype == b"IHDR":
            width, height, bit_depth, color_type = struct.unpack(">IIBB", chunk[:10])
        elif ctype == b"IDAT":
            idat.extend(chunk)
        elif ctype == b"IEND":
            break
    assert width and height and bit_depth == 8 and color_type in (2, 6), (
        f"Unsupported PNG format in {path}: {width}x{height} bd={bit_depth} ct={color_type}"
    )
    bpp = 3 if color_type == 2 else 4
    stride = width * bpp
    raw = zlib.decompress(bytes(idat))
    out = bytearray(height * stride)
    for y in range(height):
        filt = raw[y * (stride + 1)]
        row = raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)]
        dst = y * stride
        prev = dst - stride
        for x in range(stride):
            a = out[dst + x - bpp] if x >= bpp else 0
            b = out[prev + x] if y > 0 else 0
            c = out[prev + x - bpp] if (y > 0 and x >= bpp) else 0
            v = row[x]
            if filt == 0:
                out[dst + x] = v
            elif filt == 1:
                out[dst + x] = (v + a) & 0xFF
            elif filt == 2:
                out[dst + x] = (v + b) & 0xFF
            elif filt == 3:
                out[dst + x] = (v + ((a + b) >> 1)) & 0xFF
            elif filt == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                out[dst + x] = (v + pr) & 0xFF
    return width, height, bpp, out


def diff_stats(img_a, img_b, box=None):
    w, h, bpp, a = img_a
    assert (w, h, bpp) == img_b[:3]
    b = img_b[3]
    x0, y0, x1, y1 = box if box else (0, 0, w, h)
    x0, y0 = max(0, x0), max(0, y0)
    x1, y1 = min(w, x1), min(h, y1)
    changed = 0
    blue_gain = 0
    red_gain = 0
    for y in range(y0, y1):
        row = y * w * bpp
        for x in range(x0, x1):
            i = row + x * bpp
            dr = b[i] - a[i]
            dg = b[i + 1] - a[i + 1]
            db = b[i + 2] - a[i + 2]
            if dr or dg or db:
                changed += 1
                if db > 25 and db > dr + 15:
                    blue_gain += 1
                if dr > 25 and dr > db + 15:
                    red_gain += 1
    return changed, blue_gain, red_gain


def main():
    repo_root = Path(__file__).resolve().parent.parent
    openttd_bin = Path(sys.argv[1]) if len(sys.argv) > 1 else repo_root.parent / "build-gui" / "openttd"
    out_dir = Path(sys.argv[2]) if len(sys.argv) > 2 else repo_root.parent / "visual-test-out"
    if not openttd_bin.exists():
        print(f"ERROR: binary not found: {openttd_bin}", file=sys.stderr)
        return 1

    out_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        scr = Path(tmp) / "run.scr"
        scr.write_text(f"bridge_junction_visual_test {out_dir}\nquit\n", encoding="utf-8")
        cmd = [
            str(openttd_bin),
            "-v", "null:blitter=32bpp-optimized,ticks=5",
            "-s", "null",
            "-m", "null",
            "-r", "1280x720",
            "-g",
            "-d", "0",
            "-x",
        ]
        # Pass the script via OpenTTD's -c/scripts/autoexec.scr in a temp working dir? No, use a config with scripts dir or run console via stdin?
        # OpenTTD executes scripts via -q or personal_dir/scripts/autoexec.scr; invoke via -c with personal_dir? Actually write to a temp file and check!
        pdir = Path(tmp) / "Documents" / "OpenTTD"
        pdir.mkdir(parents=True)
        # Symlink baseset from ~/Documents/OpenTTD/baseset if present.
        user_baseset = Path.home() / "Documents" / "OpenTTD" / "baseset"
        if user_baseset.exists():
            (pdir / "baseset").symlink_to(user_baseset)
        cmd = [
            str(openttd_bin),
            "-v", f"null:blitter=32bpp-optimized,ticks=10,visual_test={out_dir}",
            "-s", "null",
            "-m", "null",
            "-r", "1280x720",
            "-c", str(pdir / "openttd.cfg"),
            "-g",
            "-G", "12345",
            "-x",
        ]
        # Note: OpenTTD reads scripts/autoexec.scr from cwd/personal_dir on macOS.
        res = subprocess.run(cmd, cwd=str(openttd_bin.parent), env={**os.environ, "HOME": tmp}, capture_output=True, text=True, timeout=120)
        print("OPENTTD EXIT:", res.returncode)
        if res.returncode != 0:
            print(res.stdout[-2000:])
            print(res.stderr[-2000:])
            return res.returncode

    metrics_path = out_dir / "metrics.json"
    if not metrics_path.exists():
        print("ERROR: metrics.json not produced", file=sys.stderr)
        return 2
    metrics = json.loads(metrics_path.read_text(encoding="utf-8"))
    print("METRICS:", json.dumps({k: metrics[k] for k in ("hover_ground", "hover_deck", "hover_axial")}, ensure_ascii=False))

    overview = read_png_rgb(out_dir / "01_overview.png")
    bbox = read_png_rgb(out_dir / "02_bbox_overlay.png")
    closeup = read_png_rgb(out_dir / "02b_closeup.png")
    h_ground = read_png_rgb(out_dir / "03_hover_ground_mode.png")
    h_deck = read_png_rgb(out_dir / "04_hover_deck_mode.png")
    h_invalid = read_png_rgb(out_dir / "05_hover_deck_invalid.png")
    partial_res = read_png_rgb(out_dir / "05b_partial_reservation.png")

    bbox_changed, _, _ = diff_stats(overview, bbox)
    gd_changed, _, _ = diff_stats(h_ground, h_deck)
    dx, dy = metrics["deck_diag_screen"]
    deck_box = (dx - 120, dy - 90, dx + 120, dy + 90)
    deck_changed, deck_blue, _ = diff_stats(closeup, h_deck, deck_box)
    ax, ay = metrics["deck_axial_screen"]
    axial_box = (ax - 120, ay - 90, ax + 120, ay + 90)
    inv_changed, _, inv_red = diff_stats(closeup, h_invalid, axial_box)
    partial_res_changed, _, _ = diff_stats(closeup, partial_res)

    m0 = read_png_rgb(out_dir / "06_motion_00.png")
    m11 = read_png_rgb(out_dir / "06_motion_11.png")
    motion_changed, _, _ = diff_stats(m0, m11)

    print(f"ASSERT bbox_changed={bbox_changed} gd_changed={gd_changed} deck_changed={deck_changed} deck_blue={deck_blue} inv_changed={inv_changed} inv_red={inv_red} motion_changed={motion_changed}")

    assert bbox_changed > 500, f"Bounding box overlay barely changed ({bbox_changed})"
    assert metrics["hover_ground"]["bridge"] == -1, "Ground mode must NOT select a bridge deck!"
    assert metrics["hover_deck"]["bridge"] != -1, "Bridge Deck mode MUST select the elevated bridge deck!"
    assert gd_changed > 100, f"Ground vs Deck hover screenshots did not differ ({gd_changed})"
    assert deck_blue > 50, f"Expected blue highlight on bridge deck ({deck_blue})"
    assert inv_red > 50, f"Expected red invalid highlight on axial track ({inv_red})"
    assert partial_res_changed > 200, f"Expected partial-bridge reservation darkening ({partial_res_changed})"
    assert motion_changed > 200, f"Train motion frames did not change ({motion_changed})"
    # Verify the train actually stayed on bridge 2's Y centerline after crossing j1n -> j1s (no flying off into the sky!).
    motion = metrics["motion"]
    rn2_y_center = metrics["rn2_tile"][1] * 16 + 8
    assert motion[-1]["tile_y"] == metrics["rn2_tile"][1], f"Train drifted off bridge 2: {motion[-1]}"
    assert motion[-1]["y"] == rn2_y_center, f"Train drifted off bridge 2 centerline ({motion[-1]['y']} != {rn2_y_center})"

    # Stitch motion GIF if ffmpeg is installed and working.
    ffmpeg = shutil.which("ffmpeg")
    if ffmpeg:
        gif_path = out_dir / "06_crossover_motion.gif"
        r = subprocess.run(
            [ffmpeg, "-y", "-framerate", "4", "-i", str(out_dir / "06_motion_%02d.png"), "-vf", "scale=960:-1:flags=neighbor", str(gif_path)],
            capture_output=True,
        )
        if r.returncode == 0:
            print(f"GIF written: {gif_path}")
        else:
            print(f"WARNING: ffmpeg GIF step failed (exit {r.returncode}); PNG frames preserved.")

    print("ALL VISUAL CHECKS PASSED!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
