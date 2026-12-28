#ifndef STDIO_H
#define STDIO_H

#include <stddef.h>
#include <stdint.h>
#include <stb.h>

typedef void FILE;
#define stdout ((FILE *)1)
#define stderr ((FILE *)2)
#define stdin  ((FILE *)0)

static int printf(const char *format, ...) {
    char buf[512];
    va_list args;
    va_start(args, format);
    int len = stbsp_vsnprintf(buf, sizeof(buf), format, args);
    va_end(args);

    uint64_t adc = get_avalible_display_count();
    for (uint64_t i = 0; i < adc; i++) {
        kprintf(i, buf);
    }

    return 0;
}

static int sprintf(char *str, const char *format, ...) {
    char buf[512];
    va_list args;
    va_start(args, format);
    int len = stbsp_vsprintf(buf, format, args);
    va_end(args);

    strcpy(str, buf);

    return 0;
}

static int snprintf(char *str, size_t size, const char *format, ...) {
    char buf[512];
    va_list args;
    va_start(args, format);
    int len = stbsp_vsnprintf(buf, size, format, args);
    va_end(args);

    strcpy(str, buf);

    return 0;
}

#endif