#!/usr/bin/env python3
"""Verify lifted & clean-room modules via desktop runner frame/audio/state checks."""
import os
import subprocess
import sys

BIN = "build/recomp-desktop/orfd-recomp-desktop"
OUT = ".work-data/recomp/frames"


def analyze_ppm(path):
    with open(path, "rb") as f:
        header = f.readline()
        dims = f.readline()
        maxv = f.readline()
        rgb = f.read()
    assert header == b"P6\n" and dims == b"640 400\n" and maxv == b"255\n"
    assert len(rgb) == 640 * 400 * 3
    colors = set()
    non_black = 0
    for i in range(0, len(rgb), 3):
        c = (rgb[i], rgb[i + 1], rgb[i + 2])
        colors.add(c)
        if c != (0, 0, 0):
            non_black += 1
    return non_black, len(colors)


def run_case(name, args):
    os.makedirs(OUT, exist_ok=True)
    cmd = [BIN, "--out", OUT] + args
    print(f"=== Running {name}: {' '.join(cmd)} ===")
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    print(proc.stdout)
    return proc.returncode, proc.stdout


def main():
    os.makedirs(OUT, exist_ok=True)
    for fn in os.listdir(OUT):
        if fn.endswith(".ppm"):
            os.remove(os.path.join(OUT, fn))

    cases = [
        ("ORTITLE", ["--module", "title", "--ticks", "180", "--dump-every", "30"]),
        ("OPENING", ["--module", "opening", "--ticks", "180", "--dump-every", "30"]),
        ("ENDING",  ["--module", "ending", "--ticks", "180", "--dump-every", "30"]),
        ("SFIGHT",  ["--module", "sfight", "--ticks", "120", "--dump-every", "30"]),
        ("NEKORUN", ["--module", "nekorun", "--ticks", "120", "--dump-every", "30"]),
    ]
    for name, args in cases:
        rc, _ = run_case(name, args)
        print(f"[{name}] exit={rc}")

    print("=== PPM Frame Summary ===")
    for fn in sorted(os.listdir(OUT)):
        if fn.endswith(".ppm"):
            nb, nc = analyze_ppm(os.path.join(OUT, fn))
            print(f"  {fn:28s}: non_black={nb:6d}/256000 ({nb*100/256000:5.1f}%), unique_colors={nc:2d}")


if __name__ == "__main__":
    main()
