#!/usr/bin/env python3
"""Генератор встроенного шрифта SSFN для UltraDesktop.

Настоящий Scalable Screen Font 2.0 (SFN2):
https://gitlab.com/bztsrc/scalable-font2 (GitHub-зеркало:
https://github.com/MuhammedZakir/scalable-font2)

Шаги:
  1. sfnconv растеризует DejaVuSans.ttf в bitmap 16px -> osdata/fonts/default.sfn
     (латиница, Latin-1, кириллица, общая пунктуация; одна пара -r на вход,
     диапазоны объединяются через -R и повторный вход того же TTF).
  2. default.sfn встраивается в kernel/src/gfx/font_default.c как C-массив
     (запасной шрифт ядра, если ESP без osdata).

sfnconv ищется в: $SFNCONV, ./tools/sfnconv, PATH. Сборка из исходников:
  git clone https://github.com/MuhammedZakir/scalable-font2 /tmp/scalable-font2
  make -C /tmp/scalable-font2/sfnconv   (нужны -limagequant/-lfreetype или
  bundled-объекты libsfn; при Bundled-линковке:
  gcc scalable-font2/libsfn/*.o .../potracelib/*.o .../libimagequant/*.o \
      .../freetype2/objs/*.o sfnconv/*.o -lm -o tools/sfnconv)

Использование: python3 tools/make_ssfn.py [--ttf PATH] [--sfnconv PATH]
"""
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TTF = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"
RANGES = [(32, 126), (160, 255), (1024, 1279), (8192, 8303)]  # ASCII, Latin-1, кириллица, пунктуация


def find_sfnconv(arg):
    if arg:
        return arg
    if os.environ.get("SFNCONV"):
        return os.environ["SFNCONV"]
    local = os.path.join(ROOT, "tools", "sfnconv")
    if os.path.exists(local):
        return local
    return shutil.which("sfnconv")


def main():
    args = sys.argv[1:]
    sfnconv = None
    while args:
        a = args.pop(0)
        if a == "--ttf":
            globals()["TTF"] = args.pop(0)
        elif a == "--sfnconv":
            sfnconv = args.pop(0)
        else:
            print("unknown arg:", a)
            return 2
    sfnconv = find_sfnconv(sfnconv)
    if not sfnconv:
        print("sfnconv not found: set SFNCONV, --sfnconv or put it in tools/sfnconv")
        return 1
    out_sfn = os.path.join(ROOT, "osdata/fonts/default.sfn")
    os.makedirs(os.path.dirname(out_sfn), exist_ok=True)
    cmd = [sfnconv, "-U", "-B", "16", "-R", "-t", "s",
           "-n", "UltraDesktop", "-f", "UltraDesktop", "-s", "Regular", "-v", "1.0"]
    for lo, hi in RANGES:
        cmd += ["-r", str(lo), str(hi), TTF]
    cmd.append(out_sfn)
    print("+", " ".join(cmd))
    subprocess.check_call(cmd)
    data = open(out_sfn, "rb").read()
    assert data[:4] == b"SFN2", "not an SFN2 font"
    lines = [
        "/* Встроенный шрифт SSFN 2.0 (SFN2): DejaVuSans, bitmap 16px,\n"
        " * латиница + кириллица + пунктуация. Сгенерирован из\n"
        " * osdata/fonts/default.sfn командой: python3 tools/make_ssfn.py\n"
        " * (sfnconv, https://gitlab.com/bztsrc/scalable-font2). */\n"
        "#include <stdint.h>\n\n"
        "const uint8_t ud_font_default[%d] = {\n" % len(data)
    ]
    for i in range(0, len(data), 16):
        lines.append("    " + ",".join(str(b) for b in data[i:i + 16]) + ",\n")
    lines.append("};\n\nconst uint32_t ud_font_default_len = %d;\n" % len(data))
    dst = os.path.join(ROOT, "kernel/src/gfx/font_default.c")
    open(dst, "w").write("".join(lines))
    print("wrote", out_sfn, len(data), "bytes; embedded ->", dst)
    return 0


if __name__ == "__main__":
    sys.exit(main())
