#include <services/bootcmd.h>
#include <memory.h>
#include <string.h>
#include <klog.h>

static struct boot_root_info g_root;
static char g_cmdline[512];

const char *bootcmd_cmdline(void) { return g_cmdline; }

static void copy_str(char *dst, size_t cap, const char *src, size_t len)
{
    if (cap == 0)
        return;
    size_t n = len < cap - 1 ? len : cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

static bool parse_index_spec(const char *v, size_t len, int *out)
{
    if (len == 0)
        return false;
    long n = 0;
    for (size_t i = 0; i < len; i++) {
        if (v[i] < '0' || v[i] > '9')
            return false;
        n = n * 10 + (v[i] - '0');
        if (n > 100000)
            return false;
    }
    *out = (int)n;
    return true;
}

static void set_disk_spec(const char *v, size_t len)
{
    char buf[40];
    if (len >= sizeof(buf))
        return;
    memcpy(buf, v, len);
    buf[len] = 0;
    uint8_t guid[PART_GUID_SIZE];
    if (part_guid_parse(buf, guid) == 0 && !part_guid_is_zero(guid)) {
        memcpy(g_root.disk_guid, guid, PART_GUID_SIZE);
        g_root.has_disk_guid = true;
        return;
    }
    copy_str(g_root.disk_name_spec, sizeof(g_root.disk_name_spec), v, len);
}

static void set_part_spec(const char *v, size_t len)
{
    char buf[40];
    if (len >= sizeof(buf))
        return;
    memcpy(buf, v, len);
    buf[len] = 0;
    uint8_t guid[PART_GUID_SIZE];
    if (part_guid_parse(buf, guid) == 0 && !part_guid_is_zero(guid)) {
        memcpy(g_root.part_guid, guid, PART_GUID_SIZE);
        g_root.has_part_guid = true;
        return;
    }
    int idx = -1;
    if (parse_index_spec(v, len, &idx)) {
        g_root.part_index_spec = idx;
        return;
    }
    copy_str(g_root.part_name_spec, sizeof(g_root.part_name_spec), v, len);
}

static void set_root_value(const char *v, size_t len)
{
    const char *part_prefix = "PARTUUID=";
    const char *uuid_prefix = "UUID=";
    const char *disk_prefix = "DISKUUID=";
    size_t plen = strlen(part_prefix);
    if (len > plen && memcmp(v, part_prefix, plen) == 0) {
        set_part_spec(v + plen, len - plen);
        return;
    }
    plen = strlen(uuid_prefix);
    if (len > plen && memcmp(v, uuid_prefix, plen) == 0) {
        set_part_spec(v + plen, len - plen);
        return;
    }
    plen = strlen(disk_prefix);
    if (len > plen && memcmp(v, disk_prefix, plen) == 0) {
        set_disk_spec(v + plen, len - plen);
        return;
    }
    if (len == 4 && memcmp(v, "null", 4) == 0)
        return;
    set_disk_spec(v, len);
}

void bootcmd_parse(const char *cmdline)
{
    memset(&g_root, 0, sizeof(g_root));
    g_root.part_index_spec = -1;
    g_root.part_index = -1;
    g_cmdline[0] = 0;
    if (!cmdline)
        return;
    copy_str(g_cmdline, sizeof(g_cmdline), cmdline, strlen(cmdline));
    const char *p = cmdline;
    while (*p) {
        while (*p == ' ')
            p++;
        if (!*p)
            break;
        const char *tok = p;
        while (*p && *p != ' ')
            p++;
        size_t tlen = (size_t)(p - tok);
        const char *eq = memchr(tok, '=', tlen);
        if (!eq)
            continue;
        size_t klen = (size_t)(eq - tok);
        const char *v = eq + 1;
        size_t vlen = tlen - klen - 1;
        if (klen == 8 && memcmp(tok, "rootdisk", 8) == 0)
            set_disk_spec(v, vlen);
        else if (klen == 8 && memcmp(tok, "rootpart", 8) == 0)
            set_part_spec(v, vlen);
        else if (klen == 4 && memcmp(tok, "root", 4) == 0)
            set_root_value(v, vlen);
    }
}

struct resolve_ctx {
    bool done;
};

static bool resolve_disk_matches(disk_t *disk, struct part_table_info *info)
{
    if (g_root.has_disk_guid) {
        if (info->scheme != PART_SCHEME_GPT)
            return false;
        return part_guid_equal(info->gpt_disk_guid, g_root.disk_guid);
    }
    if (g_root.disk_name_spec[0])
        return strcmp(disk->name, g_root.disk_name_spec) == 0;
    return true;
}

static bool resolve_part_matches(struct part_entry *e)
{
    if (g_root.has_part_guid)
        return part_guid_equal(e->unique_guid, g_root.part_guid);
    if (g_root.part_index_spec >= 0)
        return e->index == g_root.part_index_spec;
    if (g_root.part_name_spec[0])
        return strcmp(e->name, g_root.part_name_spec) == 0;
    return true;
}

static void resolve_cb(disk_t *disk, void *ctxp)
{
    struct resolve_ctx *ctx = (struct resolve_ctx *)ctxp;
    if (ctx->done)
        return;
    struct part_table_info info;
    memset(&info, 0, sizeof(info));
    int err = part_read_table(disk, &info);
    if (err != 0)
        return;
    if (!resolve_disk_matches(disk, &info))
        return;
    if (info.scheme == PART_SCHEME_NONE && !g_root.has_part_guid &&
        g_root.part_index_spec < 0 && !g_root.part_name_spec[0]) {
        g_root.disk = disk;
        g_root.part_index = -1;
        copy_str(g_root.disk_name, sizeof(g_root.disk_name), disk->name,
                 strlen(disk->name));
        g_root.part_name[0] = 0;
        g_root.resolved = true;
        ctx->done = true;
        return;
    }
    struct part_entry parts[32];
    int n = part_list(disk, parts, 32);
    if (n <= 0)
        return;
    for (int i = 0; i < n; i++) {
        if (!resolve_part_matches(&parts[i]))
            continue;
        g_root.disk = disk;
        g_root.part_index = parts[i].index;
        copy_str(g_root.disk_name, sizeof(g_root.disk_name), disk->name,
                 strlen(disk->name));
        copy_str(g_root.part_name, sizeof(g_root.part_name), parts[i].name,
                 strlen(parts[i].name));
        g_root.resolved = true;
        ctx->done = true;
        return;
    }
    if (g_root.has_disk_guid || g_root.disk_name_spec[0]) {
        g_root.disk = disk;
        g_root.part_index = parts[0].index;
        copy_str(g_root.disk_name, sizeof(g_root.disk_name), disk->name,
                 strlen(disk->name));
        copy_str(g_root.part_name, sizeof(g_root.part_name), parts[0].name,
                 strlen(parts[0].name));
        g_root.resolved = true;
        ctx->done = true;
    }
}

void bootcmd_resolve(void)
{
    struct resolve_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    disk_foreach(resolve_cb, &ctx);
    if (g_root.resolved) {
        char dg[40], pg[40];
        dg[0] = 0;
        pg[0] = 0;
        if (g_root.has_disk_guid)
            part_guid_format(g_root.disk_guid, dg, sizeof(dg));
        if (g_root.has_part_guid)
            part_guid_format(g_root.part_guid, pg, sizeof(pg));
        klog_loginfo("[bootcmd] root disk=%s part=%s part_index=%d disk_guid=%s part_guid=%s\n\r",
                     g_root.disk_name, g_root.part_name, g_root.part_index, dg, pg);
    } else if (g_root.has_disk_guid || g_root.has_part_guid ||
               g_root.disk_name_spec[0] || g_root.part_name_spec[0] ||
               g_root.part_index_spec >= 0) {
        klog_loginfo("[bootcmd] root specifier not found on any disk\n\r");
    }
}

const struct boot_root_info *bootcmd_root(void) { return &g_root; }

bool bootcmd_is_root_disk(disk_t *disk)
{
    return g_root.resolved && g_root.disk == disk && g_root.part_index < 0;
}

bool bootcmd_is_root_partition(disk_t *disk, struct part_entry *e)
{
    if (!g_root.resolved || !e)
        return false;
    return g_root.disk == disk && g_root.part_index >= 0 &&
           e->index == g_root.part_index;
}

void bootcmd_set_root_mounted(bool mounted) { g_root.mounted = mounted; }

bool bootcmd_root_mounted(void) { return g_root.mounted; }
