# osdata — файлы на EFI-разделе (ESP)

Содержимое этой папки `make` копирует в корень FAT-раздела образа
(`template.img`). Сюда кладутся данные, которые ядро читает уже после загрузки:
прошивки NVIDIA GSP 570.144. В ядро они не вшиваются (больше ста мегабайт),
а драйвер грузит их через VFS с ESP.

## Раскладка

```
firmware/nvidia/
  gsp-570.144.bin                 общий образ GSP (Ampere и Ada)
  ga102/booter_load-570.144.bin   загрузчик SEC2 под чип
  ga102/bootloader-570.144.bin    загрузчик GSP (RISC-V)
  ga103/ ... ga107/               то же для остальных Ampere
  ad102/ ... ad107/               то же для Ada (RTX 40)
```

Драйвер поддерживает только Ada (чипы 0x190–0x19F: ad102/ad103/ad104/ad106/ad107)
и ищет файлы по имени чипа в нижнем регистре: `firmware/nvidia/ad104/...`.
Нет файлов — `gpu gsp yes` и автозапуск при загрузке честно пишут
«Прошивка не готова», карта остаётся в probe-режиме.

## Откуда брать прошивки

Файлы 570.144 лежат в linux-firmware любого дистрибутива
(`/usr/lib/firmware/nvidia/<chip>/gsp/*-570.144.bin`, могут быть `.zst`/`.xz`):

```sh
SRC=/usr/lib/firmware/nvidia
VER=570.144
for c in ga102 ga103 ga104 ga106 ga107 ad102 ad103 ad104 ad106 ad107; do
  for f in booter_load bootloader; do
    # распаковать $SRC/$c/gsp/$f-$VER.bin[.zst|.xz] в firmware/nvidia/$c/$f-$VER.bin
  done
done
# общий образ: $SRC/ga102/gsp/gsp-$VER.bin -> firmware/nvidia/gsp-$VER.bin
```

Рядом с прошивками уместно положить `LICENCE.nvidia` из того же пакета
linux-firmware. Сами `.bin` в git не коммитим (см. `.gitignore`).
