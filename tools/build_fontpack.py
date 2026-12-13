#!/usr/bin/env python3
"""產生字型包（寫到 flash 的 fontdata 分割區，韌體以 LVGL fallback 字型使用）。

用法（需要 freetype-py，ESPHome 的 venv 已內建）：
  ~/.local/pipx/venvs/esphome/bin/python tools/build_fontpack.py firmware/build/fontpack.bin

字集：ASCII／拉丁／希臘／西里爾、標點與符號、注音、假名、
      Big5 全部漢字（繁中）、GB2312 全部漢字（簡中）、JIS X 0208 漢字（日文）、
      KS X 1001 常用韓文 2,350 字＋相容字母。
來源字型：Noto Sans TC Medium 優先；它沒有的字（約 1,900 個簡體字與韓文）
      改用 Droid Sans Fallback（Apache-2.0）。
點陣化方式與 ESPHome font 元件相同（set_pixel_sizes、FT_LOAD_RENDER|NO_BITMAP、
      每列連續打包），所以和編譯期字型的基準線一致，可以混排。

檔案格式（little-endian）：
  header 64 B：magic 'MAFP'、u16 version=1、u16 font_count、u32 total_size、u32 crc32(從 64 起到結尾)
  font 表（每個 32 B，從 offset 64 起）：
      u16 size_px、u8 bpp、u8 0、i16 line_height、i16 base_line、u32 glyph_count、
      u32 index_off、u32 bitmap_off、u32 bitmap_size、8 B 保留
  index（依 codepoint 排序，每筆 16 B）：
      u32 cp、u32 off（相對於 bitmap_off）、u16 adv_w、u8 box_w、u8 box_h、i8 ofs_x、i8 ofs_y、u16 0
"""
import struct
import sys
import zlib
from pathlib import Path

import freetype

ROOT = Path(__file__).resolve().parent.parent
FONTS = [ROOT / "firmware/fonts/NotoSansTC-Medium.ttf", ROOT / "firmware/fonts/DroidSansFallbackFull.ttf"]
SIZES = [(28, 4), (22, 4)]  # 需與 ma-player.yaml 的 font_title／font_body 相同
PARTITION_SIZE = 0xBD0000


def dbcs(enc, hi_range, lo_range):
    out = set()
    for hi in hi_range:
        for lo in lo_range:
            try:
                ch = bytes([hi, lo]).decode(enc)
            except UnicodeDecodeError:
                continue
            if len(ch) == 1:
                out.add(ord(ch))
    return out


def charset():
    cps = set(range(0x20, 0x7F)) | set(range(0xA0, 0x250))
    cps |= set(range(0x370, 0x400)) | set(range(0x400, 0x460))  # 希臘、西里爾
    cps |= set(range(0x2000, 0x2070)) | set(range(0x2100, 0x2200)) | set(range(0x2460, 0x2500))
    cps |= set(range(0x25A0, 0x2600)) | set(range(0x2600, 0x2700))
    cps |= set(range(0x3000, 0x3130))  # CJK 標點、假名、注音
    cps |= set(range(0x3131, 0x318F))  # 韓文相容字母
    cps |= set(range(0xFF00, 0xFFF0))
    lo94 = range(0xA1, 0xFF)
    cps |= dbcs("big5", range(0xA1, 0xFA), list(range(0x40, 0x7F)) + list(range(0xA1, 0xFF)))
    cps |= dbcs("gb2312", range(0xA1, 0xF8), lo94)
    cps |= dbcs("euc_jp", range(0xA1, 0xF5), lo94)
    cps |= dbcs("euc_kr", range(0xB0, 0xC9), lo94)
    return sorted(cps)


def render(face, cp, size, bpp):
    face.set_pixel_sizes(size, 0)
    face.load_char(chr(cp), freetype.FT_LOAD_RENDER | freetype.FT_LOAD_NO_BITMAP)
    g = face.glyph
    bm = g.bitmap
    w, h, pitch = bm.width, bm.rows, bm.pitch
    buf = bytes(bm.buffer)
    shift = 8 - bpp
    bits = bytearray((w * h * bpp + 7) // 8)
    pos = 0
    for y in range(h):
        row = buf[y * pitch: y * pitch + w]
        for v in row:
            px = v >> shift
            if px:
                # 與 ESPHome 相同：高位元在前、跨列連續
                for b in range(bpp):
                    if px & (1 << (bpp - b - 1)):
                        bits[(pos + b) // 8] |= 0x80 >> ((pos + b) % 8)
            pos += bpp
    adv = round(g.metrics.horiAdvance / 64)
    return bytes(bits), adv, w, h, g.bitmap_left, g.bitmap_top - h


def main():
    out = Path(sys.argv[1] if len(sys.argv) > 1 else ROOT / "firmware/build/fontpack.bin")
    faces = [freetype.Face(str(p)) for p in FONTS]
    cmaps = [{c for c, _ in f.get_chars()} for f in faces]
    cps = charset()
    plan, missing, from_fallback = [], 0, 0
    for cp in cps:
        for i, cm in enumerate(cmaps):
            if cp in cm:
                plan.append((cp, i))
                from_fallback += i > 0
                break
        else:
            missing += 1
    print(f"字集 {len(cps)}，可用 {len(plan)}（其中備援字型 {from_fallback}），兩套字型都沒有 {missing}")

    header_len = 64 + 32 * len(SIZES)
    blobs, table = [], []
    cursor = header_len
    for size, bpp in SIZES:
        faces[0].set_pixel_sizes(size, 0)
        asc = round(faces[0].size.ascender / 64)
        desc = abs(round(faces[0].size.descender / 64))
        line_h = round(faces[0].size.height / 64)
        index = bytearray()
        bitmaps = bytearray()
        for cp, fi in plan:
            bits, adv, w, h, ox, oy = render(faces[fi], cp, size, bpp)
            if w > 255 or h > 255 or not (-128 <= ox < 128) or not (-128 <= oy < 128):
                continue
            index += struct.pack("<IIHBBbbH", cp, len(bitmaps), adv, w, h, ox, oy, 0)
            bitmaps += bits
        idx_off = cursor
        bmp_off = idx_off + len(index)
        cursor = bmp_off + len(bitmaps)
        table.append(struct.pack("<HBBhhIIII8x", size, bpp, 0, line_h, line_h - asc if line_h else desc,
                                 len(index) // 16, idx_off, bmp_off, len(bitmaps)))
        blobs += [index, bitmaps]
        print(f"  {size}px {bpp}bpp：{len(index)//16} 字，索引 {len(index)/1024:.0f} KiB，點陣 {len(bitmaps)/1048576:.2f} MiB")
    body = b"".join(table) + b"".join(blobs)
    total = 64 + len(body)
    crc = zlib.crc32(body) & 0xFFFFFFFF
    header = struct.pack("<4sHHII", b"MAFP", 1, len(SIZES), total, crc).ljust(64, b"\0")
    data = header + body
    print(f"總大小 {total/1048576:.2f} MiB（分割區 {PARTITION_SIZE/1048576:.2f} MiB），crc32 {crc:08x}")
    if total > PARTITION_SIZE:
        sys.exit("超過分割區大小")
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(data)
    print(f"→ {out}")


if __name__ == "__main__":
    main()
