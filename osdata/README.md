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

## Откуда прошивки

Файлы 570.144 уже лежат в дереве (~61 МБ) — взяты из пакета linux-firmware
(`nvidia/<chip>/gsp/*-570.144.bin`, рядом `LICENCE.nvidia`). В linux-firmware
per-chip образы есть только у ga102 и ad102; остальные чипы поколения
(ga103-ga107, ad103-ad107) используют те же booter_load/bootloader своего
поколения — файлы просто разложены по каталогам чипов, как их ищет драйвер.

## X11: запуск чужих Linux-программ без перекомпиляции

В образе лежит готовый X11-стек: статический по смыслу набор бинарей и
библиотек, чтобы прекомпилированные Linux-программы (GTK/Qt/JUCE/...) могли
работать через обычный `DISPLAY`, ничего не зная про UltraDesktop.

```
usr/bin/Xvfb          сервер X11 (свой -fbdir буфер на tmpfs /dev/shm)
usr/bin/xkbcomp       компилятор раскладок, который зовёт Xvfb (через /bin/sh)
usr/lib/*.so.6 ...    X11-клиентские либы + glibc-стек (хостовые копии) +
                      собранные нами libXfont2/libXdamage/libXtst/...
usr/share/X11/xkb/    данные xkb (symbols/keycodes/rules/...), compiled/ - выход
lib64/ld-linux...     динамический загрузчик для всех этих бинарей
bin/sh                mini-sh только для popen (см. userprogs/sh.c)
bin/udx11             мост: Xvfb + программа -> окно /dev/window

usr/share/fonts/X11/misc/*.pcf   core bitmap-шрифты (miscr, 22 шт) + fonts.dir/alias
usr/share/fonts/truetype/dejavu/ DejaVu TTF (6 шт) - основа для Xft/fontconfig
usr/etc/fonts/        fonts.conf + conf.d для libfontconfig (собран с prefix=/usr)
usr/lib/libfontconfig.so.1, libexpat.so.1, libXft.so.2, libXrender.so.1
var/cache/fontconfig/ предсгенерированный кэш fontconfig (гостевые пути)
```

Запуск: `udx11 <программа> [аргументы]` (из kterm/udsh). Мост поднимает свой
Xvfb, показывает его экран в окне UltraDesktop (кадр - mmap буфера Xvfb,
ввод - XTEST), работает мини-оконным менеджером. Переменные: `UDX11_SCREEN=WxH`,
`UDX11_SCALE=1..4`, `UDX11_HEADLESS=1` (без окна, для тестов на Linux).

Как обновлять набор: `tools/stage_x11.sh` (префикс сборки и хостовые либы
описаны в шапке скрипта), шрифты и fontconfig - `tools/stage_fonts.sh`.
Мост и sh пересобираются `make -C userprogs`
(udx11 нужен X11 dev: `X11_PREFIX=...`, см. userprogs/Makefile).

Закрыто вторым проходом: core-шрифты PCF (не только встроенный "fixed"),
DejaVu TTF + fontconfig с предсгенерированным кэшем, libXft/libXrender
(для Xft-приложений), SysV SHM в ядре (shmget/shmat/shmctl/shmdt поверх
memfd; MIT-SHM теперь работает по-настоящему; msg/sem пока ENOSYS) и
SCM_RIGHTS для AF_UNIX (sendmsg/recvmsg с дескрипторами, datagram и stream).

Известные ограничения: шрифтов нет кроме miscr+DejaVu (CJK-шрифтов в образе
нет); SysV msg/sem - ENOSYS; io_uring SENDMSG/RECVMSG не прокидывают
SCM_RIGHTS (только обычный sendmsg/recvmsg).
