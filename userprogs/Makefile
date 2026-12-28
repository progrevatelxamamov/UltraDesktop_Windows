# userprogs: стандартные программы UltraDesktop -> osdata/bin.
#
# Политика (см. README.md): ТОЛЬКО динамическая линковка против обычного
# glibc хоста/цели. Никакого -static, никаких прямых сисколлов (syscall(2),
# asm-инструкций syscall) - программы пользуются только официальными
# библиотечными обёртками (printf, socket, mmap, shm_open, poll...),
# поэтому без изменений собираются обычным Linux-gcc и работают на любом
# Linux с полным Linux ABI; в UltraDesktop их обслуживает наш Linux-ABI
# слой ядра (syscall/sys_linux.c).

CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -std=c11
# Намеренно пусто: динамическая линковка по умолчанию. НЕ добавлять -static.
LDFLAGS ?=
LDLIBS  ?= -lrt

OUTDIR  := ../osdata/bin

PROGS := hello udsh sh cat ls date env shmtest socktest sigtest unixtest sysvshmtest scmtest

# udx11 - мост X11 -> /dev/window: нужен комплект X11 (заголовки и либы
# x11/xdamage/xtst/xfixes/xext). Подключается только если pkg-config их видит:
#   make -C userprogs                                   # системный /usr
#   make -C userprogs X11_PREFIX=/tmp/x11/root/usr      # наша сборка в префиксе
X11_PREFIX ?= /usr
PKG_CONFIG ?= pkg-config
UDX11_PC := $(shell PKG_CONFIG_PATH="$(X11_PREFIX)/lib/pkgconfig:$(X11_PREFIX)/share/pkgconfig" $(PKG_CONFIG) --exists x11 xdamage xtst xfixes xext 2>/dev/null && echo ok)
ifeq ($(UDX11_PC),ok)
PROGS += udx11
endif

.PHONY: all clean smoke
all: $(addprefix $(OUTDIR)/,$(PROGS))

$(OUTDIR)/% : %.c
	mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) $< -o $@ $(LDLIBS)

$(OUTDIR)/udx11 : udx11.c
	mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -I$(X11_PREFIX)/include $< -o $@ -L$(X11_PREFIX)/lib -lX11 -lXdamage -lXtst -lXfixes -lXext $(LDLIBS)

clean:
	rm -f $(addprefix $(OUTDIR)/,$(PROGS))

# Хост-проверка: собрать и прогнать каждую программу на обычном Linux.
smoke: all
	$(OUTDIR)/hello a b
	$(OUTDIR)/date "+%Y-%m-%d"
	$(OUTDIR)/env PATH | head -n 1
	$(OUTDIR)/ls . | head -n 3
	echo "smoke-line" | $(OUTDIR)/cat
	printf 'echo hi-from-udsh\nexit\n' | $(OUTDIR)/udsh
	$(OUTDIR)/sh -c "echo hi-from-sh"
	$(OUTDIR)/shmtest
	$(OUTDIR)/socktest
	$(OUTDIR)/sigtest
	$(OUTDIR)/unixtest
	$(OUTDIR)/sysvshmtest
	$(OUTDIR)/scmtest
