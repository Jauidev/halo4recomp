#!/usr/bin/env python3
"""xcolor: the renderer's false-colour view, to see which shader draws each pixel (Android).

The game paints every mesh draw opaque in a colour of its own pixel shader (or vertex shader),
leaves out the screen-space quads (lights, post-processing, HUD), and writes which colour is which
shader to files/xnative_colors.txt (graphics_system.cpp, "color ps|vs" in xnative_skip.txt).
This tool switches that on, dumps every pass of one frame (the pass inspector), and turns the
dumps into pictures with each shader's name written on the area it drew, plus a text report.

  py -3 tools/xcolor.py on [ps|vs]        false colour on, capture one frame, report
  py -3 tools/xcolor.py snap              capture again (the view stays on)
  py -3 tools/xcolor.py at X,Y [X,Y...]   which shader drew those points (1280x720) in the last capture
  py -3 tools/xcolor.py off               normal picture again

Output: work\\xcolor\\<n>\\ (pase_<cmd>_<target>.png, informe.md, pantalla.png).
"""
import os
import struct
import subprocess
import sys
import time

import numpy as np
from PIL import Image, ImageDraw

PACKAGE = "com.xport.halo4"
FILES = f"/sdcard/Android/data/{PACKAGE}/files"
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "work", "xcolor")
OUR_PREFIXES = ("color ", "passes ", "snap ", "tex ", "watch FFFFFFFFFFFFFFFF")
DUMMY_WATCH = "watch FFFFFFFFFFFFFFFF"  # a watch list is needed for a snapshot; matches nothing


def adb(*args, binary=False, check=True):
    result = subprocess.run(["adb", *args], capture_output=True)
    if check and result.returncode != 0:
        raise SystemExit(f"adb {' '.join(args)}: {result.stderr.decode(errors='replace').strip()}")
    return result.stdout if binary else result.stdout.decode(errors="replace")


def read_skip():
    text = adb("shell", f"cat {FILES}/xnative_skip.txt 2>/dev/null", check=False)
    return [l.strip() for l in text.splitlines() if l.strip()]


def write_skip(lines):
    local = os.path.join(os.environ.get("TEMP", "."), "xcolor_skip.txt")
    with open(local, "w", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    adb("push", local, f"{FILES}/xnative_skip.txt")
    adb("shell", f"chmod 666 {FILES}/xnative_skip.txt", check=False)


def others(lines):
    return [l for l in lines if not l.startswith(OUR_PREFIXES)]


# ---------- dumps ----------

def half_to_float(raw):
    return np.frombuffer(raw, dtype=np.float16).astype(np.float32)


def decode_dump(path):
    """(w, h, rgb float array h x w x 3, cmd, handle) of an xnative_tex_*.bin colour dump."""
    data = open(path, "rb").read()
    head = struct.unpack("<16I", data[:64])
    handle, vk, aspect, w, h, bpt, cmd = head[2], head[4], head[5], head[7], head[8], head[9], head[11]
    body = data[64:64 + w * h * bpt]
    if aspect != 1 or len(body) < w * h * bpt:
        return None
    if vk in (37, 44):  # RGBA8 / BGRA8
        px = np.frombuffer(body, dtype=np.uint8).reshape(h, w, 4).astype(np.float32) / 255.0
        rgb = px[:, :, [2, 1, 0]] if vk == 44 else px[:, :, :3]
    elif vk == 97:  # RGBA16F
        rgb = half_to_float(body).reshape(h, w, 4)[:, :, :3]
    elif vk == 64:  # A2B10G10R10
        u = np.frombuffer(body, dtype=np.uint32).reshape(h, w)
        rgb = np.stack([(u & 1023), (u >> 10) & 1023, (u >> 20) & 1023], axis=2).astype(np.float32) / 1023.0
    else:
        return None
    return w, h, rgb, cmd, handle


def indices(rgb):
    """The 12-bit false-colour index of each pixel, -1 where the value is not one (unpainted)."""
    scaled = rgb * 16.0
    nearest = np.rint(scaled)
    ok = (np.abs(scaled - nearest) < 0.25).all(axis=2) & (nearest >= 1).all(axis=2) & (nearest <= 16).all(axis=2)
    n = (nearest - 1).astype(np.int32)
    index = (n[:, :, 0] << 8) | (n[:, :, 1] << 4) | n[:, :, 2]
    return np.where(ok, index, -1)


def palette(index):
    """A vivid, stable colour for an index (the stored colours are hard to tell apart)."""
    h = (index * 2654435761) & 0xFFFFFFFF
    return ((h >> 24) & 255) | 64, ((h >> 16) & 255) | 64, ((h >> 8) & 255) | 64


def legend():
    text = adb("shell", f"cat {FILES}/xnative_colors.txt 2>/dev/null", check=False)
    table = {}
    for line in text.splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[0] != "mode":
            table[int(parts[0], 16)] = parts[1]
    return table


def picture(idx, table, path):
    h, w = idx.shape
    img = np.zeros((h, w, 3), dtype=np.uint8)
    found = [i for i in np.unique(idx) if i >= 0]
    for i in found:
        img[idx == i] = palette(int(i))
    image = Image.fromarray(img)
    draw = ImageDraw.Draw(image)
    stats = []
    for i in found:
        ys, xs = np.nonzero(idx == i)
        count = len(xs)
        name = table.get(int(i), f"?{int(i):03X}")
        stats.append((count, int(i), name, xs.min(), ys.min(), xs.max(), ys.max()))
        if count >= 0.002 * w * h:
            cx, cy = int(np.median(xs)), int(np.median(ys))
            draw.rectangle([cx - 2, cy - 7, cx + 8 * 6 + 2, cy + 7], fill=(0, 0, 0))
            draw.text((cx, cy - 6), name[:8], fill=(255, 255, 255))
    image.save(path)
    return sorted(stats, reverse=True)


# ---------- commands ----------

def capture(mode):
    lines = others(read_skip())
    number = int(time.time()) % 1000000
    write_skip(lines + [f"color {mode}", DUMMY_WATCH, "passes 1", "tex 1", f"snap {number}"])
    print(f"vista de colores falsos '{mode}' puesta; esperando el volcado {number}...")
    done = ""
    for _ in range(60):
        time.sleep(1)
        done = adb("shell", f"cat {FILES}/xnative_tex_done.txt 2>/dev/null", check=False)
        if f"end {number}" in done:
            break
    else:
        raise SystemExit("el juego no volcó el fotograma (¿está en partida y en primer plano?)")
    folder = os.path.join(OUT, str(number))
    os.makedirs(folder, exist_ok=True)
    names = [l.split()[0] for l in done.splitlines() if l.startswith("xnative_tex_")]
    for name in names:
        adb("pull", f"{FILES}/{name}", os.path.join(folder, name))
    with open(os.path.join(folder, "pantalla.png"), "wb") as f:
        f.write(adb("exec-out", "screencap", "-p", binary=True))
    table = legend()
    with open(os.path.join(folder, "colores.txt"), "w") as f:
        for i, h in sorted(table.items()):
            f.write(f"{i:03X} {h}\n")
    report(folder, table)
    with open(os.path.join(OUT, "ultimo.txt"), "w") as f:
        f.write(folder)


def report(folder, table):
    lines = [f"# Colores falsos: {folder}\n", "Cada pase: qué shader dibujó cada zona (al final del pase).\n"]
    dumps = sorted((f for f in os.listdir(folder) if f.startswith("xnative_tex_") and f.endswith(".bin")),
                   key=lambda f: int(f.split("_")[3]))
    for name in dumps:
        decoded = decode_dump(os.path.join(folder, name))
        if not decoded:
            continue
        w, h, rgb, cmd, handle = decoded
        idx = indices(rgb)
        if (idx >= 0).sum() == 0:
            continue
        np.save(os.path.join(folder, f"idx_{cmd}_{handle:08X}.npy"), idx)
        png = f"pase_{cmd}_{handle:08X}.png"
        stats = picture(idx, table, os.path.join(folder, png))
        lines.append(f"\n## Pase que acaba en cmd {cmd}, target {handle:08X} ({w}x{h}): `{png}`\n")
        lines.append("| shader | píxeles | caja |\n|---|---|---|")
        for count, i, nm, x0, y0, x1, y1 in stats[:25]:
            lines.append(f"| `{nm}` | {count} | {x0},{y0}-{x1},{y1} |")
    path = os.path.join(folder, "informe.md")
    open(path, "w", encoding="utf-8").write("\n".join(lines) + "\n")
    print(f"informe: {path}")


def at(points):
    folder = open(os.path.join(OUT, "ultimo.txt")).read().strip()
    table = dict(l.split() for l in open(os.path.join(folder, "colores.txt")))
    for point in points:
        x, y = (int(v) for v in point.split(","))
        print(f"({x},{y}):")
        for name in sorted((f for f in os.listdir(folder) if f.startswith("idx_")),
                           key=lambda f: int(f.split("_")[1])):
            idx = np.load(os.path.join(folder, name))
            h, w = idx.shape
            px, py = x * w // 1280, y * h // 720
            i = int(idx[py, px])
            if i >= 0:
                _, cmd, handle = name[:-4].split("_")
                print(f"  pase cmd {cmd} target {handle}: {table.get(f'{i:03X}', f'?{i:03X}')}")


def main():
    args = sys.argv[1:]
    if not args:
        print(__doc__)
        return
    if args[0] == "on":
        capture(args[1] if len(args) > 1 and args[1] in ("ps", "vs") else "ps")
    elif args[0] == "snap":
        mode = next((l.split()[1] for l in read_skip() if l.startswith("color ")), "ps")
        capture(mode)
    elif args[0] == "at":
        at(args[1:])
    elif args[0] == "off":
        write_skip(others(read_skip()))
        print("vista normal")
    else:
        print(__doc__)


if __name__ == "__main__":
    main()
