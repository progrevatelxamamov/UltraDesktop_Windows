/* Состояние батареи по ACPI: _BIF (статические данные) и _BST (текущие).
 * Используется узлом /dev/battery. Значения ACPI 0xFFFFFFFF означают "неизвестно". */

#include <services/battery.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include <uacpi/namespace.h>
#include <uacpi/types.h>
#include <mm/malloc.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#define BAT_UNKNOWN 0xFFFFFFFFULL

struct bat_info {
    int found;
    uint64_t unit;      /* 0 - мВт·ч, 1 - мА·ч */
    uint64_t design;    /* проектная ёмкость */
    uint64_t full;      /* последняя полная ёмкость */
    uint64_t state;     /* биты: 0 разряд, 1 заряд, 2 критично */
    uint64_t rate;      /* скорость разряда/заряда */
    uint64_t remain;    /* остаток */
    uint64_t volt;      /* мВ */
};

static uint64_t bat_elem(uacpi_object_array *a, size_t i, bool *ok)
{
    uint64_t v = 0;
    *ok = i < a->count && uacpi_object_get_integer(a->objects[i], &v) == UACPI_STATUS_OK;
    return *ok ? v : BAT_UNKNOWN;
}

static uacpi_object *bat_eval_pkg(uacpi_namespace_node *n, const char *path,
                                  uacpi_object_array *arr)
{
    uacpi_object *obj = NULL;
    if (uacpi_eval(n, path, NULL, &obj) != UACPI_STATUS_OK || !obj)
        return NULL;
    if (uacpi_object_get_package(obj, arr) != UACPI_STATUS_OK) {
        uacpi_object_unref(obj);
        return NULL;
    }
    return obj;
}

static uacpi_iteration_decision bat_found_cb(void *user, uacpi_namespace_node *node,
                                             uint32_t depth)
{
    struct bat_info *bi = (struct bat_info *)user;
    uacpi_object_array bif, bst;
    uacpi_object *bif_obj, *bst_obj;
    bool ok;
    (void)depth;
    if (bi->found)
        return UACPI_ITERATION_DECISION_CONTINUE;
    bif_obj = bat_eval_pkg(node, "_BIF", &bif);
    bst_obj = bat_eval_pkg(node, "_BST", &bst);
    if (!bif_obj || !bst_obj) {
        /* батарея без данных: всё равно считаем найденной, но без значений */
        bi->found = 1;
        bi->unit = BAT_UNKNOWN;
        bi->design = bi->full = bi->state = bi->rate = bi->remain = bi->volt = BAT_UNKNOWN;
    } else {
        bi->found = 1;
        bi->unit = bat_elem(&bif, 0, &ok);
        bi->design = bat_elem(&bif, 1, &ok);
        bi->full = bat_elem(&bif, 2, &ok);
        bi->state = bat_elem(&bst, 0, &ok);
        bi->rate = bat_elem(&bst, 1, &ok);
        bi->remain = bat_elem(&bst, 2, &ok);
        bi->volt = bat_elem(&bst, 3, &ok);
    }
    if (bst_obj)
        uacpi_object_unref(bst_obj);
    if (bif_obj)
        uacpi_object_unref(bif_obj);
    return UACPI_ITERATION_DECISION_BREAK;
}

static void bat_append(char **buf, size_t *len, size_t *cap, const char *s)
{
    size_t n = strlen(s);
    if (*len + n + 1 > *cap) {
        size_t nc = (*cap ? *cap : 256);
        char *nb;
        while (*len + n + 1 > nc)
            nc *= 2;
        nb = (char *)realloc(*buf, nc);
        if (!nb)
            return;
        *buf = nb;
        *cap = nc;
    }
    memcpy(*buf + *len, s, n);
    *len += n;
    (*buf)[*len] = 0;
}

static void bat_kv_u(char **buf, size_t *len, size_t *cap, const char *key, uint64_t v)
{
    char line[96];
    if (v == BAT_UNKNOWN)
        return;
    snprintf(line, sizeof(line), "POWER_SUPPLY_%s=%llu\n", key, (unsigned long long)v);
    bat_append(buf, len, cap, line);
}

char *battery_snapshot(size_t *len_out)
{
    static const char *const bat_hids[] = { "PNP0C0A", NULL };
    struct bat_info bi;
    char *buf = NULL;
    size_t len = 0, cap = 0;
    const char *status;
    uint64_t cap_pct = BAT_UNKNOWN;
    int mwh;

    memset(&bi, 0, sizeof(bi));
    uacpi_find_devices_at(uacpi_namespace_root(), bat_hids, bat_found_cb, &bi);

    bat_append(&buf, &len, &cap, "");
    if (!buf)
        return NULL;
    if (!bi.found) {
        bat_append(&buf, &len, &cap, "POWER_SUPPLY_PRESENT=0\n");
    } else {
        mwh = (bi.unit != 1);
        if (bi.full != BAT_UNKNOWN && bi.full != 0 && bi.remain != BAT_UNKNOWN)
            cap_pct = bi.remain * 100 / bi.full;
        if (bi.state & 0x4)
            status = "Not charging";
        else if (bi.state & 0x2)
            status = "Charging";
        else if (bi.state & 0x1)
            status = "Discharging";
        else if (bi.full != BAT_UNKNOWN && bi.remain != BAT_UNKNOWN && bi.remain >= bi.full)
            status = "Full";
        else
            status = "Unknown";

        bat_append(&buf, &len, &cap, "POWER_SUPPLY_NAME=BAT0\n");
        bat_append(&buf, &len, &cap, "POWER_SUPPLY_TYPE=Battery\n");
        bat_append(&buf, &len, &cap, "POWER_SUPPLY_PRESENT=1\n");
        bat_append(&buf, &len, &cap, "POWER_SUPPLY_STATUS=");
        bat_append(&buf, &len, &cap, status);
        bat_append(&buf, &len, &cap, "\n");
        if (cap_pct != BAT_UNKNOWN)
            bat_kv_u(&buf, &len, &cap, "CAPACITY", cap_pct);
        /* Единицы: мВт·ч -> ENERGY_* в мкВт·ч, мА·ч -> CHARGE_* в мкА·ч (x1000). */
        if (bi.remain != BAT_UNKNOWN)
            bat_kv_u(&buf, &len, &cap, mwh ? "ENERGY_NOW" : "CHARGE_NOW",
                     bi.remain * 1000ULL);
        if (bi.full != BAT_UNKNOWN)
            bat_kv_u(&buf, &len, &cap, mwh ? "ENERGY_FULL" : "CHARGE_FULL",
                     bi.full * 1000ULL);
        if (bi.design != BAT_UNKNOWN)
            bat_kv_u(&buf, &len, &cap, mwh ? "ENERGY_FULL_DESIGN" : "CHARGE_FULL_DESIGN",
                     bi.design * 1000ULL);
        if (bi.rate != BAT_UNKNOWN)
            bat_kv_u(&buf, &len, &cap, mwh ? "POWER_NOW" : "CURRENT_NOW", bi.rate * 1000ULL);
        if (bi.volt != BAT_UNKNOWN)
            bat_kv_u(&buf, &len, &cap, "VOLTAGE_NOW", bi.volt * 1000ULL);
    }
    if (len_out)
        *len_out = len;
    return buf;
}
