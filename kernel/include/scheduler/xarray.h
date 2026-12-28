#ifndef XARRAY_H
#define XARRAY_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct {
    uint64_t key;
    void    *value;
} xarray_entry_t;

typedef struct {
    xarray_entry_t *entries;
    size_t count;
    size_t capacity;
} xarray_t;

void  xarray_init(xarray_t *xa);
void  xarray_destroy(xarray_t *xa);
void *xarray_get(const xarray_t *xa, uint64_t key);
bool  xarray_set(xarray_t *xa, uint64_t key, void *value);
bool  xarray_remove(xarray_t *xa, uint64_t key);
size_t xarray_count(const xarray_t *xa);

/* Итерация; fn возвращает false для раннего выхода. */
bool xarray_foreach(const xarray_t *xa,
                    bool (*fn)(uint64_t key, void *val, void *ctx),
                    void *ctx);

#endif /* XARRAY_H */