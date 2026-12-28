#!/bin/sh
# Стейджинг шрифтов и fontconfig в образ:
#   osdata/usr/share/fonts/X11/misc/*.pcf (+ fonts.dir/fonts.scale)
#   osdata/usr/share/fonts/truetype/dejavu/*.ttf
#   osdata/usr/lib/libfontconfig.so.1, libexpat.so.1, libXft.so.2, libXrender.so.1
#   osdata/usr/bin/fc-{cache,list,match}
#   osdata/usr/etc/fonts/fonts.conf + conf.d (копии, не симлинки)
#   osdata/var/cache/fontconfig/*.cache-* (предсгенерированный кэш)
#
# Откуда берём (хостовая сборочная ферма /tmp/x11, см. stage_x11.sh):
#   X11_PREFIX (по умолчанию /tmp/x11/root/usr):
#     libfontconfig/fc-* (fontconfig 2.16.2, собран с --prefix=/usr и
#       установлен через DESTDIR, поэтому дефолтные пути внутри - гостевые:
#       /usr/etc/fonts, /usr/share/fonts, /usr/var/cache... то есть
#       /var/cache/fontconfig), libexpat.so.1 (ручная сборка из libexpat),
#       libXft.so.2 (ручная сборка 2.3.8), libXrender.so.1 (ручная сборка,
#       плюс наш XRenderCreateSolidFill - в старом дереве зеркала его нет),
#       bin/mkfontdir+mkfontscale.
#   BDFTOPCF (по умолчанию /tmp/x11/build/bdftopcf/bdftopcf) - ручная сборка
#     bdftopcf из дерева jtanx/bdftopcf (нужен только на хосте).
#   MISCBDF (по умолчанию /tmp/x11/src/misc) - BDF-исходники font-misc-misc.
#   DEJAVU (по умолчанию /usr/share/fonts/truetype/dejavu) - хостовые TTF.
#
# Кэш fontconfig генерируется в user+mount namespace: staged
# /usr/share/fonts биндится на хостовый /usr/share/fonts, поэтому в кэше
# лежат гостевые абсолютные пути шрифтов.
set -eu

X11_PREFIX=${X11_PREFIX:-/tmp/x11/root/usr}
BDFTOPCF=${BDFTOPCF:-/tmp/x11/build/bdftopcf/bdftopcf}
MISCBDF=${MISCBDF:-/tmp/x11/src/misc}
DEJAVU=${DEJAVU:-/usr/share/fonts/truetype/dejavu}
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
DST=$ROOT/osdata
MISC=$DST/usr/share/fonts/X11/misc
TTF=$DST/usr/share/fonts/truetype/dejavu

mkdir -p "$MISC" "$TTF" "$DST/usr/lib" "$DST/usr/bin" \
         "$DST/usr/etc/fonts/conf.d" "$DST/usr/share/fontconfig/conf.avail" \
         "$DST/usr/share/xml/fontconfig" "$DST/var/cache/fontconfig"

# --- Core bitmap fonts: BDF -> PCF + fonts.dir/fonts.scale -------------------
# Латинский набор miscr (без ja/ko/k14/nil2).
for f in 4x6 5x7 5x8 6x9 6x10 6x12 6x13 6x13B 6x13O 7x13 7x13B 7x13O \
         7x14 7x14B 8x13 8x13B 8x13O 9x15 9x15B 9x18 9x18B 10x20; do
    "$BDFTOPCF" -o "$MISC/$f.pcf" "$MISCBDF/$f.bdf"
done
export PATH=$X11_PREFIX/bin:$PATH
# mkfontdir - сгенерённый скрипт meson; его shebang может указывать
# на отсутствующий интерпретатор, зовём через sh напрямую.
LD_LIBRARY_PATH=$X11_PREFIX/lib sh "$X11_PREFIX/bin/mkfontdir" "$MISC"

# fonts.alias: короткие имена (10x20, 6x13, fixed) -> XLFD из fonts.dir.
# PCF в fonts.dir даёт одно имя на файл (iso10646-1), алиасы строим оттуда же.
awk 'NR>1 { n=$1; sub(/\.pcf$/, "", n); print n, $2 }
     $1 == "6x13.pcf" { print "fixed", $2 }' "$MISC/fonts.dir" > "$MISC/fonts.alias"

# --- TrueType: DejaVu ---------------------------------------------------------
cp -L "$DEJAVU"/*.ttf "$TTF/"

# --- fontconfig/Xft runtime ---------------------------------------------------
cp -L "$X11_PREFIX/lib/x86_64-linux-gnu/libfontconfig.so.1" "$DST/usr/lib/libfontconfig.so.1"
cp -L "$X11_PREFIX/lib/libexpat.so.1"   "$DST/usr/lib/libexpat.so.1"
cp -L "$X11_PREFIX/lib/libXft.so.2"     "$DST/usr/lib/libXft.so.2"
cp -L "$X11_PREFIX/lib/libXrender.so.1" "$DST/usr/lib/libXrender.so.1"
for b in fc-cache fc-list fc-match; do
    cp -L "$X11_PREFIX/bin/$b" "$DST/usr/bin/$b"
done
cp -L "$X11_PREFIX/etc/fonts/fonts.conf" "$DST/usr/etc/fonts/fonts.conf"
cp -L "$X11_PREFIX/etc/fonts/conf.d/"*.conf "$DST/usr/etc/fonts/conf.d/"
cp -L "$X11_PREFIX/share/fontconfig/conf.avail/"*.conf "$DST/usr/share/fontconfig/conf.avail/"
cp -L "$X11_PREFIX/share/xml/fontconfig/fonts.dtd" "$DST/usr/share/xml/fontconfig/fonts.dtd" 2>/dev/null || true

# --- Предсгенерированный кэш ---------------------------------------------------
# Копия fonts.conf с <cachedir> в staged-дерево (в самом fonts.conf там
# /var/cache/fontconfig). Имя кэш-файла зависит только от пути шрифтовой
# директории, поэтому подмена cachedir содержимое кэша не меняет.
GENCONF=$(mktemp)
sed "s|<cachedir>/var/cache/fontconfig</cachedir>|<cachedir>$DST/var/cache/fontconfig</cachedir>|" \
    "$DST/usr/etc/fonts/fonts.conf" > "$GENCONF"

unshare -rm env \
    LD_LIBRARY_PATH=$X11_PREFIX/lib/x86_64-linux-gnu:$X11_PREFIX/lib \
    FONTCONFIG_FILE=$GENCONF \
    HOME=/tmp/fc-home \
    XDG_CACHE_HOME=/tmp/fc-xdg \
    sh -c '
        set -eu
        mount --bind "'"$DST"'/usr/share/fonts" /usr/share/fonts
        mkdir -p "$HOME" "$XDG_CACHE_HOME"
        "'"$X11_PREFIX"'/bin/fc-cache" -f
    '
rm -f "$GENCONF"

echo "staged fonts+fontconfig into $DST/usr/share/fonts, $DST/usr/etc/fonts, $DST/var/cache/fontconfig"
du -sh "$DST/usr/share/fonts" "$DST/var/cache/fontconfig"
ls "$DST/var/cache/fontconfig"
