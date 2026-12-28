#ifndef STDLIB_H
#define STDLIB_H

#include <stddef.h>
#include <mm/malloc.h>

void *calloc(size_t nmemb, size_t size);
void *realloc(void *ptr, size_t size);
/* lwIP cc.h держит свою static inline копию atoi; внешняя декларация после
   неё — ошибка компилятора. */
#ifndef LWIP_ARCH_CC_H
int atoi(const char *s);
#endif
long atol(const char *s);
int abs(int v);
void qsort(void *base, size_t nmemb, size_t size, int (*compar)(const void *, const void *));

#endif