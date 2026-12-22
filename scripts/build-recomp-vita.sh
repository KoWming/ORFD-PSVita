#!/usr/bin/env bash
# Cross-compile PS Vita ARM32 vita2d GPU VPK using the existing read-only VitaSDK.
# Usage: bash scripts/build-recomp-vita.sh [--versioned]
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)"
if [[ -f "$ROOT/env.sh" ]]; then
    source "$ROOT/env.sh"
else
    export VITASDK="${VITASDK:-/usr/local/vitasdk}"
    if [[ -x "$VITASDK/bin/arm-vita-eabi-g++" ]]; then
        export PATH="$VITASDK/bin:$PATH"
    fi
fi

[[ -x "$VITASDK/bin/arm-vita-eabi-g++" && -f "$VITASDK/share/vita.toolchain.cmake" ]] || {
    printf 'Existing VitaSDK not found: %s\n' "$VITASDK" >&2
    exit 1
}

GEN_DIR="$ROOT/.work-data/recomp/gen"
if [[ ! -f "$GEN_DIR/mod_ortitle.cpp" || ! -f "$GEN_DIR/mod_orfield_hot.cpp" || ! -f "$GEN_DIR/mod_orbtl_hot.cpp" ]]; then
    printf 'Missing generated modules in %s; run scripts/build-recomp-desktop.sh first\n' "$GEN_DIR" >&2
    exit 1
fi

RAW_VER="1.0.0"
if [[ -n "${ORFD_RELEASE_VERSION:-}" ]]; then
    RAW_VER="${ORFD_RELEASE_VERSION#v}"
elif [[ -f "$ROOT/VERSION" ]]; then
    RAW_VER="$(tr -d ' \t\r\n' < "$ROOT/VERSION")"
fi
# Derive PS Vita param.sfo XX.YY APP_VER from semver (e.g. 1.2.3 -> 01.02)
APP_VER="$(python3 - "$RAW_VER" <<'PY'
import re, sys
m = re.match(r'^(\d+)\.(\d+)', sys.argv[1])
if m:
    print(f"{min(99, int(m.group(1))):02d}.{min(99, int(m.group(2))):02d}")
else:
    print("01.00")
PY
)"

BUILD="$ROOT/build/recomp-vita"
CLEAN_OUTER="${ORFD_USE_CLEAN_OUTER_MODULES:-ON}"
cmake -S "$ROOT/recomp" -B "$BUILD" \
    -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
    -DCMAKE_BUILD_TYPE=Release \
    -DORFD_BUILD_VITA=ON \
    -DORFD_USE_CLEAN_OUTER_MODULES="$CLEAN_OUTER" \
    -DORFD_APP_VER="$APP_VER" \
    -DORFD_GEN_DIR="$GEN_DIR"
cmake --build "$BUILD" -j"${ORFD_BUILD_JOBS:-2}"
printf 'Built PS Vita VPK: %s (version=%s, app_ver=%s, clean_outer=%s)\n' \
    "$BUILD/ORFD_RECOMP.vpk" "$RAW_VER" "$APP_VER" "$CLEAN_OUTER"

if [[ "${1:-}" == "--versioned" ]]; then
    DIST="$ROOT/dist"
    mkdir -p -- "$DIST"
    OUT_NAME="ORFD_RECOMP-v${RAW_VER}.vpk"
    cp -f -- "$BUILD/ORFD_RECOMP.vpk" "$DIST/$OUT_NAME"
    (cd "$DIST" && sha256sum "$OUT_NAME" > "$OUT_NAME.sha256")
    printf 'Packaged versioned VPK: %s\n' "$DIST/$OUT_NAME"
fi
