/* env - печать переменных окружения; с аргументами - значение каждой
 * названной переменной (как printenv). environ/getenv из glibc. */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>

extern char **environ;

int main(int argc, char **argv)
{
    int i, rc = 0;
    if (argc < 2) {
        for (i = 0; environ[i]; i++)
            puts(environ[i]);
        return 0;
    }
    for (i = 1; i < argc; i++) {
        const char *v = getenv(argv[i]);
        if (!v) {
            rc = 1;
            continue;
        }
        puts(v);
    }
    return rc;
}
