#!/bin/sh
# Стейджинг X11-набора в образ: osdata/usr/bin/{Xvfb,xkbcomp}, osdata/usr/lib/*.so,
# osdata/lib64/ld-linux-x86-64.so.2, osdata/usr/share/X11/xkb/**.
#
# Откуда берём:
#   X11_PREFIX (по умолчанию /tmp/x11/root/usr) - префикс сборки из исходников:
#     Xvfb, xkbcomp, libXfont2/libfontenc/libfreetype/libpixman/libXau/libxkbfile
#     (meson-сборка), libXdamage/libXtst/libXext/libXfixes (собраны вручную gcc
#     из деревьев openkylin, обязательно с -DXTHREADS в XlibConf.h - иначе
#     смещения Display не совпадают с хостовым libX11 и расширения висят).
#   HOSTLIB (по умолчанию /lib/x86_64-linux-gnu) - хостовые копии:
#     libX11.so.6, libxcb.so.1, libXdmcp.so.6, libbsd.so.0, libmd.so.0,
#     libc.so.6, libm.so.6, libz.so.1, libcrypto.so.3 - те же, против которых
#     собираются userprogs; свой libX11 мы пока не собираем.
#
# ВАЖНО при пересборке libXfont2: ручной config.h обязан содержать
#   #define XFONT_BITMAP 1 / BUILD_FREETYPE 1 / XFONT_PCFFORMAT 1 / XFONT_BDFFORMAT 1
# Иначе register.c соберётся без регистрации bitmap/FreeType рендереров:
# сервер читает fonts.dir, но записей не добавляет (FontFileMatchRenderer
# возвращает NULL) - core-шрифты молча не грузятся, остаются одни builtins.
#
# Мост udx11 и /bin/sh сюда не входят: их кладёт make -C userprogs в osdata/bin.
# Шрифты и fontconfig стейджит tools/stage_fonts.sh.
set -eu

X11_PREFIX=${X11_PREFIX:-/tmp/x11/root/usr}
HOSTLIB=${HOSTLIB:-/lib/x86_64-linux-gnu}
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
DST=$ROOT/osdata

mkdir -p "$DST/usr/bin" "$DST/usr/lib" "$DST/lib64" "$DST/usr/share/X11"

# Сервер и компилятор раскладок.
cp -L "$X11_PREFIX/bin/Xvfb" "$DST/usr/bin/Xvfb"
cp -L "$X11_PREFIX/bin/xkbcomp" "$DST/usr/bin/xkbcomp"

# Наши библиотеки: файл кладём под именем SONAME (cp -L снимает симлинки).
for so in libpixman-1.so.0 libXfont2.so.2 libfreetype.so.6 libfontenc.so.1 \
          libXau.so.6 libxkbfile.so.1 libXdamage.so.1 libXtst.so.6 \
          libXext.so.6 libXfixes.so.3; do
    cp -L "$X11_PREFIX/lib/$so" "$DST/usr/lib/$so"
done

# Хостовые библиотеки (glibc-стек и X11-клиентский стек).
for so in libc.so.6 libm.so.6 libz.so.1 libcrypto.so.3 libX11.so.6 \
          libxcb.so.1 libXdmcp.so.6 libbsd.so.0 libmd.so.0; do
    cp -L "$HOSTLIB/$so" "$DST/usr/lib/$so"
done
cp -L "$HOSTLIB/ld-linux-x86-64.so.2" "$DST/lib64/ld-linux-x86-64.so.2"

# Данные xkb: symbols/keycodes/rules(evdev+base)/compat/types/geometry.
# compiled/ создаёт мост при запуске (mkdir), но для FAT-ESP удобнее готовая.
rm -rf "$DST/usr/share/X11/xkb"
cp -r "$X11_PREFIX/share/X11/xkb" "$DST/usr/share/X11/xkb"
mkdir -p "$DST/usr/share/X11/xkb/compiled"
touch "$DST/usr/share/X11/xkb/compiled/.keep"

echo "staged X11 into $DST/usr (+ $DST/lib64/ld-linux-x86-64.so.2)"
du -sh "$DST/usr" "$DST/lib64"
