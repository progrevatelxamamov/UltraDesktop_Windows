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

PROGS := hello udsh cat ls date env shmtest socktest sigtest unixtest

.PHONY: all clean smoke
all: $(addprefix $(OUTDIR)/,$(PROGS))

$(OUTDIR)/% : %.c
	mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) $< -o $@ $(LDLIBS)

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
	$(OUTDIR)/shmtest
	$(OUTDIR)/socktest
	$(OUTDIR)/sigtest
	$(OUTDIR)/unixtest
