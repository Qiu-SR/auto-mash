#!/usr/bin/env python3
"""核对界面文案用到的汉字是否都已收录在 oled_font.h。

缺字不会报错，只会静默不显示（例如"浊""曲""线"都不在字库里），
所以新增文案后应当跑一次本脚本。只依赖标准库。

用法：
    python Check-OledGlyphs.py
    python Check-OledGlyphs.py --add 浊曲线    # 打印需要补进字库的字符，便于传给 Generate-OledFont.py
"""
import argparse
import pathlib
import re
import sys

HERE = pathlib.Path(__file__).resolve().parent
APPLICATION = HERE.parent / "Firmware" / "Application"
SCAN_SUFFIXES = {".c", ".h"}
SKIP_FILES = {"oled_font.h"}


def load_font():
    text = (APPLICATION / "oled_font.h").read_text(encoding="utf-8")
    tail = text[text.index("static const HanGlyph hanFont[]"):]
    return {int(code) for code in re.findall(r"\{(\d{3,5}),\{", tail)}


def decode_c_string(raw):
    """把 C 字符串里的 \\xNN 转义还原成 UTF-8 文本。"""
    out = bytearray()
    i = 0
    while i < len(raw):
        if raw.startswith("\\x", i) and i + 3 < len(raw):
            out.append(int(raw[i + 2:i + 4], 16))
            i += 4
        elif raw.startswith("\\n", i) or raw.startswith("\\r", i) or raw.startswith("\\t", i):
            i += 2
        elif raw[i] == "\\":
            i += 2
        else:
            out.extend(raw[i].encode("utf-8"))
            i += 1
    try:
        return out.decode("utf-8")
    except UnicodeDecodeError:
        return None


def collect_strings():
    for path in sorted(APPLICATION.iterdir()):
        if path.suffix not in SCAN_SUFFIXES or path.name in SKIP_FILES:
            continue
        text = path.read_text(encoding="utf-8")
        for match in re.finditer(r'"((?:[^"\\]|\\.)*)"', text):
            decoded = decode_c_string(match.group(1))
            if decoded:
                yield path.name, decoded


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--add", metavar="文本", help="这些字符将被视为期望收录，仅做报告")
    args = parser.parse_args()

    font = load_font()
    missing = {}
    for name, text in collect_strings():
        for ch in text:
            if ord(ch) > 127 and ord(ch) not in font:
                missing.setdefault(name, set()).add(ch)

    if args.add:
        wanted = [ch for ch in args.add if ord(ch) > 127]
        for ch in wanted:
            if ord(ch) not in font:
                print(f"待补字模: {ch} U+{ord(ch):04X} {ord(ch)}")
        return 0

    print(f"字库条目: {len(font)}")
    if not missing:
        print("界面文案用到的汉字全部已收录。")
        return 0

    print("以下字符缺字，界面里会静默不显示：")
    for name, chars in sorted(missing.items()):
        detail = " ".join(f"{ch}(U+{ord(ch):04X})" for ch in sorted(chars))
        print(f"  {name}: {detail}")
    print("\n补字模：在 Generate-OledFont.py 的字符集里加入这些字后重新生成 oled_font.h。")
    return 1


if __name__ == "__main__":
    sys.exit(main())
