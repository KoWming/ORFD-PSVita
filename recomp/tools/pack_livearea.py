#!/usr/bin/env python3
"""Inject clean-room sce_sys LiveArea assets into a Vita VPK (space-safe)."""
import os
import sys
import zipfile


def main() -> int:
    if len(sys.argv) != 3:
        sys.stderr.write("Usage: pack_livearea.py <vpk_path> <sce_sys_dir>\n")
        return 1
    vpk_path, src_dir = sys.argv[1], sys.argv[2]
    rel_files = [
        "icon0.png",
        "livearea/contents/bg.png",
        "livearea/contents/startup.png",
        "livearea/contents/template.xml",
    ]
    # Rebuild archive cleanly without duplicate entries
    tmp_path = vpk_path + ".tmp"
    skip = {"sce_sys/" + f for f in rel_files}
    with zipfile.ZipFile(vpk_path, "r") as zin, zipfile.ZipFile(
        tmp_path, "w", compression=zipfile.ZIP_DEFLATED
    ) as zout:
        for item in zin.infolist():
            if item.filename not in skip:
                zout.writestr(item, zin.read(item.filename))
        for f in rel_files:
            full = os.path.join(src_dir, f)
            zout.write(full, arcname="sce_sys/" + f)
    os.replace(tmp_path, vpk_path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
