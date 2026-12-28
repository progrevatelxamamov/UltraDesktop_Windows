#include <scheduler/xarray.h>
#include <mm/malloc.h>
#include <memory.h>

void xarray_init(xarray_t *xa) {
    xa->entries  = NULL;
    xa->count    = 0;
    xa->capacity = 0;
}

void xarray_destroy(xarray_t *xa) {
    if (xa->entries) free(xa->entries);
    xarray_init(xa);
}

void *xarray_get(const xarray_t *xa, uint64_t key) {
    for (size_t i = 0; i < xa->count; i++)
        if (xa->entries[i].key == key)
            return xa->entries[i].value;
    return NULL;
}

static bool xarray_grow(xarray_t *xa) {
    size_t new_cap = xa->capacity ? xa->capacity * 2 : 16;
    xarray_entry_t *n = (xarray_entry_t *)malloc(new_cap * sizeof(*n));
    if (!n) return false;
    if (xa->entries) {
        memcpy(n, xa->entries, xa->count * sizeof(*n));
        free(xa->entries);
    }
    xa->entries  = n;
    xa->capacity = new_cap;
    return true;
}

bool xarray_set(xarray_t *xa, uint64_t key, void *value) {
    for (size_t i = 0; i < xa->count; i++) {
        if (xa->entries[i].key == key) {
            xa->entries[i].value = value;
            return true;
        }
    }
    if (xa->count >= xa->capacity) {
        if (!xarray_grow(xa)) return false;
    }
    xa->entries[xa->count].key   = key;
    xa->entries[xa->count].value = value;
    xa->count++;
    return true;
}

bool xarray_remove(xarray_t *xa, uint64_t key) {
    for (size_t i = 0; i < xa->count; i++) {
        if (xa->entries[i].key == key) {
            xa->entries[i] = xa->entries[xa->count - 1];
            xa->count--;
            return true;
        }
    }
    return false;
}

size_t xarray_count(const xarray_t *xa) { return xa->count; }

bool xarray_foreach(const xarray_t *xa,
                    bool (*fn)(uint64_t, void *, void *), void *ctx) {
    for (size_t i = 0; i < xa->count; i++)
        if (!fn(xa->entries[i].key, xa->entries[i].value, ctx))
            return false;
    return true;
}