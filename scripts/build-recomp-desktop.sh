#!/usr/bin/env bash
# Lift all 7 ORFD modules into .work-data/recomp/gen/ and build desktop verification binary.
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)"
if [[ -f "$ROOT/env.sh" ]]; then
    source "$ROOT/env.sh"
fi

REF_DIR="$ROOT/.work-data/recomp/ref-data"
GEN_DIR="$ROOT/.work-data/recomp/gen"
SEEDS_DIR="$ROOT/.work-data/recomp/seeds"
mkdir -p -- "$REF_DIR" "$GEN_DIR" "$SEEDS_DIR" "$ROOT/.work-data/recomp/frames" "$ROOT/.work-data/recomp/saves"

# Prepare read-only working copy from ORFD.zip if missing
python3 - "$ROOT/ORFD.zip" "$REF_DIR" <<'PY'
import os, sys, zipfile
zpath, out_dir = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(zpath) as z:
    for fn in ['OPENING.DAT','ORTITLE.DAT','ENDING.DAT','ORFIELD.DAT','ORBTL.DAT','SFIGHT.DAT','NEKORUN.DAT','OR.DAT','APPARE01.SAV','APPARE02.SAV']:
        dst = os.path.join(out_dir, fn)
        if not os.path.exists(dst):
            with open(dst, 'wb') as f:
                f.write(z.read(fn))
PY

for spec in "OPENING:8:OPENING.DAT" "ORTITLE:6:ORTITLE.DAT" "ENDING:9:ENDING.DAT" "ORFIELD:0:ORFIELD.DAT" "ORBTL:1:ORBTL.DAT" "SFIGHT:2:SFIGHT.DAT" "NEKORUN:3:NEKORUN.DAT"; do
    IFS=: read -r name id fn <<< "$spec"
    seed_arg=()
    if [[ -f "$SEEDS_DIR/${name,,}.txt" ]]; then
        seed_arg=(--seeds "$SEEDS_DIR/${name,,}.txt")
    fi
    hot_arg=()
    if [[ "$name" == "ORFIELD" ]]; then
        hot_arg=(--hot-output "$GEN_DIR/mod_${name,,}_hot.cpp" --hot-segs "1000,126e,1278,1299,135b,15b5,1f05")
    elif [[ "$name" == "ORBTL" ]]; then
        hot_arg=(--hot-output "$GEN_DIR/mod_${name,,}_hot.cpp" --hot-segs "1000")
    fi
    python3 "$ROOT/recomp/tools/orfd_recomp.py" \
        --input "$REF_DIR/$fn" --name "$name" --id "$id" --dat-name "$fn" \
        --output "$GEN_DIR/mod_${name,,}.cpp" "${hot_arg[@]}" "${seed_arg[@]}"
done

cmake -S "$ROOT/recomp" -B "$ROOT/build/recomp-desktop" \
    -DCMAKE_BUILD_TYPE=Release \
    -DORFD_GEN_DIR="$GEN_DIR"
cmake --build "$ROOT/build/recomp-desktop" -j2
printf 'Built desktop binary: %s\n' "$ROOT/build/recomp-desktop/orfd-recomp-desktop"
