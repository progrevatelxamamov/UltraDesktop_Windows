#ifndef STDLIB_H
#define STDLIB_H

#include <stddef.h>
#include <mm/malloc.h>

void *calloc(size_t nmemb, size_t size);
void *realloc(void *ptr, size_t size);
void qsort(void *base, size_t nmemb, size_t size, int (*compar)(const void *, const void *));

#endif