# userprogs — стандартные программы UltraDesktop

Исходники программ, которые собираются в **`osdata/bin/`** (на ESP они
лежат в корне ФС как `/bin/...`, меню «Пуск» в ядре запускает именно
оттуда). Иконки для них рисует `tools/make_icons.py` в `osdata/icons/`
(PNG для внешних инструментов + `.rgba` + встроенные в ядро массивы
`kernel/src/gfx/icons.c`).

## Программы

| Файл | Бинарь | Что делает |
|---|---|---|
| `hello.c` | `hello` | приветствие, печатает argv |
| `udsh.c` | `udsh` | минимальная командная оболочка (exit/cd/help/echo/env + внешние из PATH) |
| `cat.c` | `cat` | вывод файлов или stdin |
| `ls.c` | `ls` | список каталога |
| `date.c` | `date` | дата/время (+ epoch) |
| `env.c` | `env` | переменные окружения |
| `shmtest.c` | `shmtest` | POSIX SHM: `shm_open`+`mmap(MAP_SHARED)`, родитель пишет — ребёнок читает |
| `socktest.c` | `socktest` | TCP loopback + `poll`: listen/accept vs connect/send/recv |
| `sigtest.c` | `sigtest` | сигналы: `sigaction`/`signal`, `raise`, `sigprocmask`, pending |
| `unixtest.c` | `unixtest` | AF_UNIX: `socketpair` + именованный datagram в `/tmp` |
| `sysvshmtest.c` | `sysvshmtest` | SysV SHM: `shmget`/`shmat`/`shmctl(IPC_RMID)`, fork-ребёнок читает |
| `scmtest.c` | `scmtest` | SCM_RIGHTS: `sendmsg`/`recvmsg` с fd (stream, offset-доставка, datagram) |

## Правила сборки (важно)

- **Только динамическая линковка.** Никакого `-static`: программы
  линкуются против обычного системного glibc и в рантайме подтягивают
  его через `PT_INTERP`, как любая Linux-программа.
- **Никаких прямых сисколлов.** Запрещены `syscall(2)` и asm-инструкции
  `syscall` — только официальные библиотечные обёртки
  (`printf`, `socket`, `mmap`, `shm_open`, `poll`, `fork`/`execvp`, …).
- **Только официальные чистые библиотеки** (в первую очередь glibc).
  Никаких вендорных/форкнутых libc и хаков под наше ядро.
- **Полная совместимость с Linux:** всё собирается обычным хостовым
  `cc` (`make -C userprogs`) и без изменений работает на обычном Linux;
  в UltraDesktop тот же бинарь обслуживает Linux-ABI слой ядра
  (`kernel/src/syscall/sys_linux.c`: сокеты/epoll/futex/clone/memfd+shm…).

## Сборка

```sh
make -C userprogs        # -> ../osdata/bin/{hello,udsh,cat,ls,date,env,shmtest,socktest,sigtest,unixtest,sysvshmtest,scmtest}
make -C userprogs smoke  # + хост-прогон каждой программы
make -C userprogs clean
```

Бинари в `osdata/bin/` не коммитятся (как и прошивки в `osdata/firmware/`
см. `.gitignore`) — собираются из этих исходников на машине разработчика.
