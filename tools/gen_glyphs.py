"""產生編譯期字型的字集（只含介面固定文字；動態文字由 flash 字型包補足）。

用法：~/.local/pipx/venvs/esphome/bin/python tools/gen_glyphs.py
掃描 firmware/ma-player.yaml、firmware/ui/*.h、firmware/components/music_assistant/*.cpp 裡的非 ASCII 字，
加上 ASCII、拉丁補充與常用標點，輸出 firmware/fonts/ui_glyphs.yaml（ESPHome font 的 glyphs）。
只保留 Noto Sans TC 有的字並去重（ESPHome 不允許重複字元）。
"""
from pathlib import Path

import freetype

ROOT = Path(__file__).resolve().parent.parent
FONT = ROOT / "firmware/fonts/NotoSansTC-Medium.ttf"
SOURCES = [ROOT / "firmware/ma-player.yaml", *sorted((ROOT / "firmware/ui").glob("*.h")),
           *sorted((ROOT / "firmware/components/music_assistant").glob("*.cpp"))]
OUT = ROOT / "firmware/fonts/ui_glyphs.yaml"

cmap = {c for c, _ in freetype.Face(str(FONT)).get_chars()}
chars = [chr(c) for c in range(0x20, 0x7F)] + [chr(c) for c in range(0xA0, 0x100)]
chars += list("…—–‘’“”•·□、。，：；！？（）「」『』《》〈〉【】～％＋－")
for src in SOURCES:
    chars += [ch for ch in src.read_text(encoding="utf-8") if ord(ch) > 0x7F]
seen, result = set(), []
for ch in chars:
    if ch in seen or ord(ch) not in cmap or ch in "\"\\" or 0xF0000 <= ord(ch):
        continue
    seen.add(ch)
    result.append(ch)
OUT.write_text("# 自動產生：tools/gen_glyphs.py（勿手改）\n\"" + "".join(result) + "\"\n", encoding="utf-8")
print(f"{len(result)} glyphs -> {OUT.relative_to(ROOT)}")
