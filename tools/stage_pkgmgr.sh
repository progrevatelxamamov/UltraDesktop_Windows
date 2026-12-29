#!/bin/sh
# Стейджинг пакетного менеджера в образ: хостовые dpkg/apt в osdata/usr/bin,
# методы apt в osdata/usr/lib/apt, замыкание разделяемых библиотек - в
# osdata/usr/lib (по SONAME, cp -L), скелет /etc/apt + /var/lib/dpkg.
#
# Бинари собраны под prefix=/usr, поэтому в госте ищут именно
# /etc/apt, /var/lib/dpkg, /usr/lib/apt/methods - раскладка 1-в-1.
# dpkg ставится из локальных .deb сразу; apt update/install ходят в
# Debian bookworm (sources.list ниже) - нужен рабочий DNS/сеть в госте.
# APT::Sandbox::User=root обязателен: пользователя _apt в образе нет.
#
# Запуск на хосте (хост - Debian bookworm x86-64):
#   tools/stage_pkgmgr.sh
# Проверка замыкания после стейджинга:
#   LD_LIBRARY_PATH=osdata/usr/lib osdata/usr/bin/dpkg --version
set -eu

HOSTLIB=${HOSTLIB:-/lib/x86_64-linux-gnu}
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
DST=$ROOT/osdata

mkdir -p "$DST/usr/bin" "$DST/usr/lib" "$DST/usr/lib/apt" \
         "$DST/etc/apt/apt.conf.d" "$DST/etc/apt/trusted.gpg.d" \
         "$DST/etc/dpkg" \
         "$DST/var/lib/dpkg/info" "$DST/var/lib/dpkg/updates" \
         "$DST/var/lib/apt/lists/partial" "$DST/var/cache/apt/archives/partial" \
         "$DST/var/log/apt"

# --- Бинари и методы apt -----------------------------------------------------
for b in dpkg dpkg-deb apt apt-get gpgv; do
    cp -L /usr/bin/$b "$DST/usr/bin/$b"
done
# dpkg проверяет наличие этих программ при install-операциях.
cp -L /usr/sbin/ldconfig /usr/sbin/start-stop-daemon "$DST/usr/bin/"
cp -rL /usr/lib/apt/. "$DST/usr/lib/apt/"

# --- Замыкание библиотек: ldd рекурсивно (бинари -> либы -> их либы) --------
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
: > "$TMP/list"   # найденные файлы библиотек в HOSTLIB
: > "$TMP/todo"   # объекты, чьи зависимости ещё не развернули
: > "$TMP/seen"   # уже развёрнутые объекты (анти-циклы)
for b in /usr/bin/dpkg /usr/bin/dpkg-deb /usr/bin/apt /usr/bin/apt-get \
         /usr/bin/gpgv /usr/sbin/ldconfig /usr/sbin/start-stop-daemon \
         "$DST/usr/lib/apt/methods/"*; do
    [ -f "$b" ] && echo "$b" >> "$TMP/todo"
done
while [ -s "$TMP/todo" ]; do
    obj=$(head -n 1 "$TMP/todo"); tail -n +2 "$TMP/todo" > "$TMP/q2"; mv "$TMP/q2" "$TMP/todo"
    echo "$obj" >> "$TMP/seen"
    ldd "$obj" 2>/dev/null | awk '/=> \//{print $3} /^\//{print $1}' | while read -r p; do
        soname=$(basename "$p")
        case "$soname" in
            linux-vdso*|ld-linux*|ld64*) continue ;;
        esac
        target=$HOSTLIB/$soname
        [ -f "$target" ] || continue
        grep -qx "$target" "$TMP/list" || echo "$target" >> "$TMP/list"
        if ! grep -qx "$target" "$TMP/seen" && ! grep -qx "$target" "$TMP/todo"; then
            echo "$target" >> "$TMP/todo"
        fi
    done
done
sort -u "$TMP/list" -o "$TMP/list"
while read -r f; do
    cp -L "$f" "$DST/usr/lib/$(basename "$f")"
done < "$TMP/list"
echo "staged libs: $(wc -l < "$TMP/list")"

# --- Скелет конфигурации ------------------------------------------------------
cat > "$DST/etc/apt/sources.list" <<'EOF'
deb http://deb.debian.org/debian bookworm main contrib non-free non-free-firmware
deb http://deb.debian.org/debian bookworm-updates main contrib non-free non-free-firmware
deb http://security.debian.org/debian-security bookworm-security main contrib non-free non-free-firmware
EOF
cat > "$DST/etc/apt/apt.conf.d/99ud" <<'EOF'
// UltraDesktop: пользователя _apt в образе нет, качаем от root.
APT::Sandbox::User "root";
Acquire::http::Timeout "30";
Acquire::https::Timeout "30";
EOF
cp -L /etc/apt/trusted.gpg.d/*.gpg "$DST/etc/apt/trusted.gpg.d/" 2>/dev/null || true
cp -L /etc/apt/trusted.gpg.d/*.asc "$DST/etc/apt/trusted.gpg.d/" 2>/dev/null || true
: > "$DST/etc/dpkg/dpkg.cfg"
# Пустая база dpkg: dpkg сам заведёт записи при первой установке.
: > "$DST/var/lib/dpkg/status"
touch "$DST/var/lib/dpkg/info/.keep" "$DST/var/lib/apt/lists/.keep" \
      "$DST/var/cache/apt/archives/.keep"
cat > "$DST/etc/resolv.conf" <<'EOF'
nameserver 8.8.8.8
nameserver 1.1.1.1
EOF

echo "ok: dpkg/apt staged into $DST/usr/bin (+ /etc/apt, /var/lib/dpkg)"
du -sh "$DST/usr/lib" "$DST/usr/bin"
