#!/usr/bin/env python3
"""Generate compact 4-bit anti-aliased Chinese/ASCII glyph header for PS Vita OSD."""
import pathlib
from PIL import Image, ImageDraw, ImageFont

CJK_FONT_PATH = "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf"
LATIN_FONT_PATH = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"
OUT_HDR = pathlib.Path(__file__).resolve().parent.parent / "platform/vita/osd_font_zh.hpp"

# Every character needed for Boot Splash, Chinese OSD Menu, Toast Badges, and FPS HUD
CHARS_STR = (
    " 0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
    ":：./-+%()[]<>·×○□△↑↓←→"
    "天晴传伏龙之章系统设置原生重编译正在加载游戏资源"
    "画面比例宽屏复古全屏拉伸点对点滤镜双线性柔和锐利采样"
    "移动速度原版倍速流畅极速键冲刺开启关闭方框功能对话快进切换"
    "背景音乐音量效帧率显示退出确认取消返回选择调整提示按"
    "增加金钱当前万后可用满"
)

CHARS = sorted(set(CHARS_STR), key=ord)


def rasterize_font(size_px: int):
    font_cjk = ImageFont.truetype(CJK_FONT_PATH, size_px)
    font_lat = ImageFont.truetype(LATIN_FONT_PATH, max(12, size_px - 1))
    ascent, descent = font_cjk.getmetrics()
    line_h = ascent + descent
    glyphs = []
    blob = bytearray()
    for ch in CHARS:
        font = font_cjk if ord(ch) >= 0x2E80 else font_lat
        adv = max(1, int(round(font.getlength(ch))))
        bbox = font.getbbox(ch, anchor="ls")
        if bbox is None:
            glyphs.append((ord(ch), 0, 0, 0, 0, adv, len(blob)))
            continue
        x0, y0, x1, y1 = bbox
        w = max(0, x1 - x0)
        h = max(0, y1 - y0)
        if w == 0 or h == 0:
            glyphs.append((ord(ch), 0, 0, 0, 0, adv, len(blob)))
            continue
        img = Image.new("L", (w + 2, h + 2), 0)
        draw = ImageDraw.Draw(img)
        draw.text((-x0 + 1, -y0 + 1), ch, fill=255, font=font, anchor="ls")
        bw, bh = w + 2, h + 2
        off = len(blob)
        px = img.tobytes()
        for i in range(0, bw * bh, 2):
            hi = px[i] >> 4
            lo = (px[i + 1] >> 4) if (i + 1 < bw * bh) else 0
            blob.append((hi << 4) | lo)
        glyphs.append((ord(ch), x0 - 1, y0 - 1 + ascent, bw, bh, adv, off))
    return line_h, ascent, glyphs, bytes(blob)


def emit_font_table(f, prefix: str, size_px: int):
    line_h, ascent, glyphs, blob = rasterize_font(size_px)
    f.write(f"static constexpr int {prefix}_LINE_H = {line_h};\n")
    f.write(f"static constexpr int {prefix}_ASCENT = {ascent};\n")
    f.write(f"static constexpr size_t {prefix}_COUNT = {len(glyphs)};\n")
    f.write(f"static const uint8_t {prefix}_PIXELS[{len(blob)}] = {{\n")
    for i in range(0, len(blob), 16):
        chunk = ",".join(f"0x{b:02x}" for b in blob[i:i + 16])
        f.write(f"    {chunk},\n")
    f.write("};\n")
    f.write(f"static const OsdGlyph {prefix}_GLYPHS[{len(glyphs)}] = {{\n")
    for cp, ox, oy, w, h, adv, off in glyphs:
        f.write(f"    {{0x{cp:04x}u, {ox}, {oy}, {w}, {h}, {adv}, {off}u}},\n")
    f.write("};\n\n")
    print(f"Generated {prefix} ({size_px}px): {len(glyphs)} glyphs, {len(blob)} bytes")


def main():
    OUT_HDR.parent.mkdir(parents=True, exist_ok=True)
    with open(OUT_HDR, "w", encoding="utf-8") as f:
        f.write("#pragma once\n")
        f.write("// Auto-generated clean-room 4-bit anti-aliased Chinese/ASCII OSD glyph atlas\n")
        f.write("// Rasterized from Droid Sans Fallback (Apache-2.0) by recomp/tools/gen_osd_font.py\n")
        f.write("#include <cstddef>\n")
        f.write("#include <cstdint>\n\n")
        f.write("namespace orfd::osd_font {\n\n")
        f.write("struct OsdGlyph {\n")
        f.write("    uint32_t codepoint;\n")
        f.write("    int8_t xoff;\n")
        f.write("    int8_t yoff;\n")
        f.write("    uint8_t w;\n")
        f.write("    uint8_t h;\n")
        f.write("    uint8_t adv;\n")
        f.write("    uint32_t offset;\n")
        f.write("};\n\n")
        emit_font_table(f, "kFont22", 22)
        emit_font_table(f, "kFont16", 16)
        f.write("} // namespace orfd::osd_font\n")
    print(f"Wrote {OUT_HDR} ({OUT_HDR.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
