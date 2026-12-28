#include <stb.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

size_t strlen(const char *s) {
    size_t len = 0;
    while (s[len]) len++;
    return len;
}

int strcmp(const char *s1, const char *s2) {
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}

int strncmp(const char *s1, const char *s2, size_t n) {
    while (n && *s1 && (*s1 == *s2)) {
        s1++;
        s2++;
        n--;
    }
    if (n == 0) return 0;
    return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}

char *strcpy(char *dest, const char *src) {
    char *saved = dest;
    while ((*dest++ = *src++));
    return saved;
}

char *strncpy(char *dest, const char *src, size_t n) {
    char *saved = dest;
    while (n && (*dest++ = *src++)) n--;
    while (n--) *dest++ = 0;
    return saved;
}

void qsort(void *base, size_t nmemb, size_t size, int (*compar)(const void *, const void *)) {
    if (nmemb < 2 || size == 0 || !base || !compar) {
        return;
    }

    uint8_t *bytes = (uint8_t *)base;
    for (size_t gap = nmemb / 2; gap > 0; gap /= 2) {
        for (size_t i = gap; i < nmemb; i++) {
            for (size_t j = i; j >= gap && compar(bytes + (j - gap) * size, bytes + j * size) > 0; j -= gap) {
                uint8_t *a = bytes + (j - gap) * size;
                uint8_t *b = bytes + j * size;
                for (size_t k = 0; k < size; k++) {
                    uint8_t tmp = a[k];
                    a[k] = b[k];
                    b[k] = tmp;
                }
            }
        }
    }
}

char *strcat(char *dest, const char *src) {
    char *ptr = dest;

    while (*dest != '\0') {
        dest++;
    }

    while (*src != '\0') {
        *dest = *src;
        dest++;
        src++;
    }

    *dest = '\0';

    return ptr;
}

const char *strchr(const char *str, int c) {
    while (*str != '\0') {
        if (*str == (char)c) {
            return str;
        }
        str++;
    }
    if (c == '\0') {
        return str;
    }
    return NULL;
}

char *strstr(const char *haystack, const char *needle) {
    if (!*needle) {
        return (char *)haystack;
    }

    while (*haystack) {
        const char *h = haystack;
        const char *n = needle;

        while (*h && *n && (*h == *n)) {
            h++;
            n++;
        }

        if (!*n) {
            return (char *)haystack;
        }

        haystack++;
    }

    return NULL;
}
char *strncat(char *dest, const char *src, size_t n) {
    char *ptr = dest;
    while (*dest != '\0') dest++;
    while (n && *src != '\0') {
        *dest = *src;
        dest++;
        src++;
        n--;
    }
    *dest = '\0';
    return ptr;
}

char *strrchr(const char *str, int c) {
    const char *last = NULL;
    while (*str != '\0') {
        if (*str == (char)c) last = str;
        str++;
    }
    if (c == '\0') return (char *)str;
    return (char *)last;
}

void *memchr(const void *s, int c, size_t n) {
    const unsigned char *p = s;
    while (n--) {
        if (*p == (unsigned char)c) return (void *)p;
        p++;
    }
    return NULL;
}

char *strdup(const char *s) {
    size_t len = strlen(s) + 1;
    char *p = malloc(len);
    if (!p) return NULL;
    memcpy(p, s, len);
    return p;
}

char *strtok(char *str, const char *delim) {
    static char *save = NULL;
    char *s = str ? str : save;
    if (!s) return NULL;
    while (*s && strchr(delim, *s)) s++;
    if (!*s) {
        save = s;
        return NULL;
    }
    char *tok = s;
    while (*s && !strchr(delim, *s)) s++;
    if (*s) {
        *s = '\0';
        save = s + 1;
    } else {
        save = s;
    }
    return tok;
}

static int ct_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

int atoi(const char *s) {
    int r = 0;
    int neg = 0;
    while (ct_is_space(*s)) s++;
    if (*s == '-' || *s == '+') {
        neg = (*s == '-');
        s++;
    }
    while (*s >= '0' && *s <= '9') {
        r = r * 10 + (*s - '0');
        s++;
    }
    return neg ? -r : r;
}

long atol(const char *s) {
    long r = 0;
    int neg = 0;
    while (ct_is_space(*s)) s++;
    if (*s == '-' || *s == '+') {
        neg = (*s == '-');
        s++;
    }
    while (*s >= '0' && *s <= '9') {
        r = r * 10 + (*s - '0');
        s++;
    }
    return neg ? -r : r;
}

int abs(int v) {
    return v < 0 ? -v : v;
}
