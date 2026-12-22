#!/usr/bin/env python3
"""
Clean-room CD-DA -> compact stereo 4-bit IMA-ADPCM pack (ORFD_BGM.ADP) converter.
Converts ORFD.cue + ORFD.bin (655 MB Red Book PCM) into a compact single binary
pack (~82 MB at 22050 Hz stereo or ~164 MB at 44100 Hz stereo) decoded natively
by recomp/runtime/orfd_audio.cpp with zero external codec dependencies.
"""

import argparse
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import zipfile

STEP_TABLE = [
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230,
    253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
    1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
    3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
]
INDEX_TABLE = [-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8]


def parse_cue(cue_text: str, total_sectors: int):
    tracks = []
    cur_num = None
    cur_audio = False
    for line in cue_text.splitlines():
        parts = line.strip().split()
        if not parts:
            continue
        if parts[0] == "TRACK" and len(parts) >= 3:
            cur_num = int(parts[1])
            cur_audio = (parts[2].upper() == "AUDIO")
        elif parts[0] == "INDEX" and len(parts) >= 3 and parts[1] == "01" and cur_audio and cur_num is not None:
            m, s, f = (int(x) for x in parts[2].split(":"))
            tracks.append((cur_num, (m * 60 + s) * 75 + f))
    result = []
    for i, (num, start) in enumerate(tracks):
        end = tracks[i + 1][1] if i + 1 < len(tracks) else total_sectors
        result.append((num, start, end))
    return result


def encode_stereo_ima_c(pcm_bytes: bytes) -> bytes:
    """Fast stereo IMA-ADPCM encoder using a tiny source-hashed local C helper."""
    cc = shutil.which("gcc") or shutil.which("cc")
    if not cc:
        raise RuntimeError("C compiler (gcc/cc) is required by pack_audio.py to encode IMA-ADPCM")
    tmpdir = os.environ.get("TMPDIR", ".work-data/tmp")
    os.makedirs(tmpdir, exist_ok=True)
    helper_code = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
static const int16_t step_tab[89] = {
    7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,
    50,55,60,66,73,80,88,97,107,118,130,143,157,173,190,209,230,
    253,279,307,337,371,408,449,494,544,598,658,724,796,876,963,
    1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,2749,3024,3327,
    3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,10442,11487,
    12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767
};
static const int8_t idx_tab[16] = {-1,-1,-1,-1,2,4,6,8,-1,-1,-1,-1,2,4,6,8};
static inline uint8_t enc_one(int16_t sample, int32_t *pred, int32_t *idx) {
    int32_t step = step_tab[*idx];
    int32_t diff = sample - *pred;
    uint8_t code = 0;
    if (diff < 0) { code = 8; diff = -diff; }
    int32_t vpdiff = step >> 3;
    if (diff >= step) { code |= 4; diff -= step; vpdiff += step; }
    step >>= 1;
    if (diff >= step) { code |= 2; diff -= step; vpdiff += step; }
    step >>= 1;
    if (diff >= step) { code |= 1; vpdiff += step; }
    if (code & 8) *pred -= vpdiff; else *pred += vpdiff;
    if (*pred > 32767) *pred = 32767;
    if (*pred < -32768) *pred = -32768;
    *idx += idx_tab[code];
    if (*idx < 0) *idx = 0;
    if (*idx > 88) *idx = 88;
    return code;
}
int main(void) {
    int32_t pl = 0, il = 0, pr = 0, ir = 0;
    int16_t buf[8192];
    uint8_t out[4096];
    for (;;) {
        size_t n = fread(buf, 4, 4096, stdin);
        if (!n) break;
        for (size_t i = 0; i < n; ++i) {
            uint8_t nl = enc_one(buf[i * 2], &pl, &il);
            uint8_t nr = enc_one(buf[i * 2 + 1], &pr, &ir);
            out[i] = (uint8_t)((nl & 0xF) | ((nr & 0xF) << 4));
        }
        fwrite(out, 1, n, stdout);
    }
    return 0;
}
"""
    tag = hashlib.sha256(helper_code.encode("utf-8")).hexdigest()[:12]
    enc_bin = os.path.join(tmpdir, f"ima_enc_helper_{tag}")
    if not os.path.exists(enc_bin):
        c_src = os.path.join(tmpdir, f"ima_enc_helper_{tag}.c")
        with open(c_src, "w", encoding="utf-8") as f:
            f.write(helper_code)
        subprocess.check_call([cc, "-O2", c_src, "-o", enc_bin])
        os.remove(c_src)
    proc = subprocess.run([enc_bin], input=pcm_bytes, stdout=subprocess.PIPE, check=True)
    return proc.stdout


def main():
    ap = argparse.ArgumentParser(description="Pack ORFD CD-DA tracks into compact ORFD_BGM.ADP")
    ap.add_argument("--zip", default="ORFD.zip", help="Source ORFD.zip archive")
    ap.add_argument("--rate", type=int, default=22050, help="Target sample rate (22050 or 44100)")
    ap.add_argument("--output", required=True, help="Output ORFD_BGM.ADP path (under .work-data/)")
    args = ap.parse_args()

    if args.rate != 44100 and not shutil.which("ffmpeg"):
        sys.stderr.write("ERROR: ffmpeg is required when resampling to != 44100 Hz\n")
        raise SystemExit(1)

    with zipfile.ZipFile(args.zip) as z:
        names = set(z.namelist())
        if "ORFD.cue" not in names or "ORFD.bin" not in names:
            sys.stderr.write(f"ERROR: {args.zip} must contain ORFD.cue and ORFD.bin\n")
            raise SystemExit(1)
        cue_text = z.read("ORFD.cue").decode("latin1")
        bin_info = z.getinfo("ORFD.bin")
        total_sectors = bin_info.file_size // 2352
        tracks = parse_cue(cue_text, total_sectors)
        print(f"Found {len(tracks)} CD-DA tracks in {args.zip}; encoding at {args.rate} Hz stereo IMA-ADPCM...")

        encoded_blobs = []
        with z.open("ORFD.bin") as bf:
            cur_pos = 0
            for num, start_sec, end_sec in tracks:
                start_byte = start_sec * 2352
                length_bytes = (end_sec - start_sec) * 2352
                if start_byte > cur_pos:
                    # Stream-skip forward inside zip entry
                    skip = start_byte - cur_pos
                    while skip > 0:
                        chunk = bf.read(min(skip, 1024 * 1024))
                        if not chunk:
                            break
                        skip -= len(chunk)
                        cur_pos += len(chunk)
                raw_pcm = bf.read(length_bytes)
                cur_pos += len(raw_pcm)
                if args.rate != 44100:
                    proc = subprocess.run(
                        ["ffmpeg", "-v", "error", "-f", "s16le", "-ar", "44100", "-ac", "2",
                         "-i", "pipe:0", "-f", "s16le", "-ar", str(args.rate), "-ac", "2", "pipe:1"],
                        input=raw_pcm, stdout=subprocess.PIPE, check=True
                    )
                    pcm_use = proc.stdout
                else:
                    pcm_use = raw_pcm
                adp = encode_stereo_ima_c(pcm_use)
                frames = len(pcm_use) // 4
                encoded_blobs.append((num, args.rate, 2, adp, frames))
                print(f"  Track {num:02d}: {len(raw_pcm)/1024/1024:5.1f} MB -> {len(adp)/1024/1024:4.2f} MB ({frames} frames)")

    out_dir = os.path.dirname(args.output)
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)
    header_size = 12 + len(encoded_blobs) * 24
    offset = header_size
    with open(args.output, "wb") as out:
        out.write(b"ORFDADP1")
        out.write(struct.pack("<I", len(encoded_blobs)))
        for num, rate, ch, blob, frames in encoded_blobs:
            out.write(struct.pack("<6I", num, rate, ch, offset, len(blob), frames))
            offset += len(blob)
        for _, _, _, blob, _ in encoded_blobs:
            out.write(blob)
    total_mb = os.path.getsize(args.output) / (1024 * 1024)
    print(f"Wrote {args.output} ({total_mb:.2f} MB total for {len(encoded_blobs)} tracks)")


if __name__ == "__main__":
    main()
