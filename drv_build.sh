#!/bin/sh
set -e

ROOT_DIR="$(pwd)"
OUT_DIR="$ROOT_DIR/bootimage/Drivers"

mkdir -p "$OUT_DIR"

find . -mindepth 2 -type f -name "build.sh" | sort | while IFS= read -r script; do
    dir="$(dirname "$script")"
    echo "==> Сборка в каталоге: $dir"
    
    (
        cd "$ROOT_DIR/$dir"
        sh ./build.sh
    )
done

find . -mindepth 2 -type f -name "build.sh" | sort | while IFS= read -r script; do
    dir="$(dirname "$script")"
    echo "==> Сборка в каталоге: $dir"

    (
        cd "$ROOT_DIR/$dir"
        sh ./build.sh

        for ko in *.ko; do
            if [ -f "$ko" ]; then
                echo "    -> Копирование $ko в $OUT_DIR/"
                cp -f "$ko" "$OUT_DIR/"
            fi
        done
    )
done