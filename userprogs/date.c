/* date - текущие дата и время. time/localtime/strftime из glibc;
 * время берётся обычным CLOCK_REALTIME через libc (без своих сисколлов). */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <string.h>
#include <time.h>

int main(int argc, char **argv)
{
    time_t now = time(NULL);
    struct tm tmv;
    char buf[128];
    const char *fmt = "%Y-%m-%d %H:%M:%S %Z";
    int i;
    for (i = 1; i < argc; i++) {
        if (argv[i][0] == '+') {
            fmt = argv[i] + 1;
            break;
        }
        fprintf(stderr, "date: unexpected argument '%s'\n", argv[i]);
        return 1;
    }
    if (!localtime_r(&now, &tmv)) {
        perror("localtime");
        return 1;
    }
    if (strftime(buf, sizeof(buf), fmt, &tmv) == 0) {
        /* Формат не поместился: печатаем как есть обрезанным. */
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
    }
    puts(buf);
    printf("epoch=%lld\n", (long long)now);
    return 0;
}
