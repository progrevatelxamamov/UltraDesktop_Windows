/* hello - приветствие. Стандартная программа UltraDesktop (osdata/bin).
 * Только обычная Linux-библиотека (glibc, динамическая линковка),
 * никаких прямых сисколлов и никакой статики - см. README.md. */
#include <stdio.h>

int main(int argc, char **argv)
{
    int i;
    puts("UltraDesktop: приветствие из /bin/hello");
    printf("argc=%d argv[0]=%s\n", argc, argc > 0 ? argv[0] : "(null)");
    for (i = 1; i < argc; i++)
        printf("argv[%d]=%s\n", i, argv[i]);
    return 0;
}
