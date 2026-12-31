// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
#include <drv/nvidia.h>
#include <fs/vfs.h>
#include <mm/malloc.h>
#include <services/bootcmd.h>
#include <stb.h> /* kprintf */
#include <string.h>

static uint32_t nv_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t nv_rd64(const uint8_t *p)
{
    return (uint64_t)nv_rd32(p) | ((uint64_t)nv_rd32(p + 4) << 32);
}

static uint32_t nv_rd16(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static bool nv_fits(uint64_t len, uint64_t off, uint64_t size)
{
    return off <= len && size <= len - off;
}

struct nvidia_bin_info nvidia_parse_bin(const uint8_t *d, uint64_t len)
{
    const uint32_t BIN_MAGIC = 0x10DE, BIN_HEADER = 24;
    struct nvidia_bin_info b;
    memset(&b, 0, sizeof(b));
    if (!nv_fits(len, 0, BIN_HEADER) || nv_rd32(d) != BIN_MAGIC)
        return b;
    b.header_offset = nv_rd32(d + 12);
    b.data_offset = nv_rd32(d + 16);
    b.data_size = nv_rd32(d + 20);
    b.ok = nv_fits(len, b.data_offset, b.data_size);
    return b;
}

struct nvidia_booter_info nvidia_parse_booter(const uint8_t *d, uint64_t len)
{
    const uint32_t HS_HEADER = 36, META = 12, LOAD_HEADER = 20, APP = 8;
    struct nvidia_booter_info o;
    memset(&o, 0, sizeof(o));
    struct nvidia_bin_info b = nvidia_parse_bin(d, len);
    if (!b.ok) {
        o.problem = "нет заголовка файла";
        return o;
    }
    if (!nv_fits(len, b.header_offset, HS_HEADER)) {
        o.problem = "нет заголовка HS";
        return o;
    }
    const uint8_t *h = d + b.header_offset;
    uint32_t patch_at = nv_rd32(h + 8), patch_sig_at = nv_rd32(h + 12),
             meta_at = nv_rd32(h + 16);
    uint32_t num_sig_at = nv_rd32(h + 24), load_at = nv_rd32(h + 28);
    if (!nv_fits(len, patch_at, 4) || !nv_fits(len, patch_sig_at, 4) ||
        !nv_fits(len, meta_at, META) || !nv_fits(len, num_sig_at, 4) ||
        !nv_fits(len, load_at, LOAD_HEADER + APP)) {
        o.problem = "заголовок HS указывает мимо файла";
        return o;
    }
    o.data_offset = b.data_offset;
    o.data_size = b.data_size;
    o.patch_location = nv_rd32(d + patch_at);
    o.signature_count = nv_rd32(d + num_sig_at);
    if (!o.signature_count) {
        o.problem = "файл без подписей";
        return o;
    }
    o.signature_size = nv_rd32(h + 4) / o.signature_count;
    o.signature_offset = nv_rd32(h) + nv_rd32(d + patch_sig_at);
    if (!nv_fits(len, o.signature_offset, nv_rd32(h + 4))) {
        o.problem = "подписи за концом файла";
        return o;
    }
    o.fuse_version = nv_rd32(d + meta_at);
    o.engine_mask = nv_rd32(d + meta_at + 4);
    o.ucode_id = nv_rd32(d + meta_at + 8);
    const uint8_t *load = d + load_at;
    o.dmem_offset = nv_rd32(load + 8);
    o.dmem_size = nv_rd32(load + 12);
    o.nmem_offset = nv_rd32(load);
    o.nmem_size = nv_rd32(load + 4);
    o.imem_offset = nv_rd32(load + 20);
    o.imem_size = nv_rd32(load + 24);
    if (o.patch_location < o.dmem_offset) {
        o.problem = "подпись вне данных";
        return o;
    }
    o.pkc_data_offset = o.patch_location - o.dmem_offset;
    /* imem_offset - адрес в IMEM, не смещение в файле: код app лежит в
       файле сразу за nmem (смещение nmem_size), как в nouveau. */
    if (!nv_fits(o.data_size, 0, o.nmem_size + o.imem_size) ||
        !nv_fits(o.data_size, o.dmem_offset, o.dmem_size) ||
        !nv_fits(o.data_size, o.patch_location, o.signature_size)) {
        o.problem = "код за концом данных";
    }
    return o;
}

int nvidia_booter_signature_index(const struct nvidia_booter_info *b,
                                  uint32_t fuse_version)
{
    if (!fuse_version)
        return (int)b->signature_count - 1;
    if (fuse_version > b->fuse_version)
        return -1;
    uint32_t index = b->fuse_version - fuse_version;
    return index < b->signature_count ? (int)index : -1;
}

struct nvidia_riscv_info nvidia_parse_bootloader(const uint8_t *d, uint64_t len)
{
    const uint32_t DESC_SIZE = 56;
    struct nvidia_riscv_info o;
    memset(&o, 0, sizeof(o));
    struct nvidia_bin_info b = nvidia_parse_bin(d, len);
    if (!b.ok || !nv_fits(len, b.header_offset, DESC_SIZE)) {
        o.problem = "нет заголовка загрузчика";
        return o;
    }
    const uint8_t *h = d + b.header_offset;
    o.data_offset = b.data_offset;
    o.data_size = b.data_size;
    o.app_version = nv_rd32(h + 28);
    o.manifest_offset = nv_rd32(h + 32);
    o.manifest_size = nv_rd32(h + 36);
    o.monitor_data_offset = nv_rd32(h + 40);
    o.monitor_data_size = nv_rd32(h + 44);
    o.monitor_code_offset = nv_rd32(h + 48);
    o.monitor_code_size = nv_rd32(h + 52);
    if (!nv_fits(o.data_size, o.manifest_offset, o.manifest_size) ||
        !nv_fits(o.data_size, o.monitor_data_offset, o.monitor_data_size) ||
        !nv_fits(o.data_size, o.monitor_code_offset, o.monitor_code_size)) {
        o.problem = "части загрузчика за концом файла";
    }
    return o;
}

bool nvidia_find_elf_section(const uint8_t *d, uint64_t len, const char *name,
                             struct nvidia_elf_section *out)
{
    const uint32_t ELF_HEADER = 64, SECTION_HEADER = 64;
    memset(out, 0, sizeof(*out));
    if (!nv_fits(len, 0, ELF_HEADER) || d[0] != 0x7F || d[1] != 'E' ||
        d[2] != 'L' || d[3] != 'F' || d[4] != 2)
        return false;
    uint64_t table = nv_rd64(d + 0x28);
    uint32_t entry = nv_rd16(d + 0x3A), count = nv_rd16(d + 0x3C),
             names = nv_rd16(d + 0x3E);
    if (entry < SECTION_HEADER || names >= count ||
        !nv_fits(len, table, (uint64_t)entry * count))
        return false;
    uint64_t strings = nv_rd64(d + table + (uint64_t)names * entry + 0x18);
    uint64_t strings_size =
        nv_rd64(d + table + (uint64_t)names * entry + 0x20);
    if (!nv_fits(len, strings, strings_size))
        return false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *s = d + table + (uint64_t)i * entry;
        uint64_t at = strings + nv_rd32(s);
        uint64_t k = 0;
        while (name[k] && at + k < strings + strings_size &&
               d[at + k] == (uint8_t)name[k])
            ++k;
        if (name[k] || at + k >= strings + strings_size || d[at + k])
            continue;
        out->offset = nv_rd64(s + 0x18);
        out->size = nv_rd64(s + 0x20);
        out->found = nv_fits(len, out->offset, out->size);
        return out->found;
    }
    return false;
}

bool nvidia_fw_read_at(int fd, uint64_t off, void *buf, uint64_t len)
{
    if (vfs_lseek(fd, (int64_t)off, SEEK_SET) < 0)
        return false;
    uint8_t *p = (uint8_t *)buf;
    while (len) {
        uint32_t want = len > 65536 ? 65536 : (uint32_t)len;
        ssize_t n = vfs_read(fd, p, want);
        if (n <= 0)
            return false;
        p += n;
        len -= (uint64_t)n;
    }
    return true;
}

bool nvidia_find_elf_section_fd(int fd, uint64_t len, const char *name,
                                struct nvidia_elf_section *out)
{
    const uint32_t ELF_HEADER = 64, SECTION_HEADER = 64;
    memset(out, 0, sizeof(*out));
    uint8_t eh[ELF_HEADER];
    if (!nv_fits(len, 0, ELF_HEADER) || !nvidia_fw_read_at(fd, 0, eh, ELF_HEADER))
        return false;
    if (eh[0] != 0x7F || eh[1] != 'E' || eh[2] != 'L' || eh[3] != 'F' ||
        eh[4] != 2)
        return false;
    uint64_t table = nv_rd64(eh + 0x28);
    uint32_t entry = nv_rd16(eh + 0x3A), count = nv_rd16(eh + 0x3C),
             names = nv_rd16(eh + 0x3E);
    if (entry < SECTION_HEADER || names >= count ||
        !nv_fits(len, table, (uint64_t)entry * count))
        return false;
    uint64_t table_bytes = (uint64_t)entry * count;
    uint8_t *sects = (uint8_t *)malloc((size_t)table_bytes);
    if (!sects)
        return false;
    if (!nvidia_fw_read_at(fd, table, sects, table_bytes)) {
        free(sects);
        return false;
    }
    uint64_t strings = nv_rd64(sects + (uint64_t)names * entry + 0x18);
    uint64_t strings_size = nv_rd64(sects + (uint64_t)names * entry + 0x20);
    if (!nv_fits(len, strings, strings_size) || strings_size > (1u << 20)) {
        free(sects);
        return false;
    }
    uint8_t *strs = (uint8_t *)malloc((size_t)(strings_size ? strings_size : 1));
    if (!strs) {
        free(sects);
        return false;
    }
    if (!nvidia_fw_read_at(fd, strings, strs, strings_size)) {
        free(strs);
        free(sects);
        return false;
    }
    bool found = false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *s = sects + (uint64_t)i * entry;
        uint32_t name_off = nv_rd32(s);
        if (name_off >= strings_size)
            continue;
        const char *sn = (const char *)strs + name_off;
        uint64_t maxlen = strings_size - name_off;
        uint64_t k = 0;
        while (name[k] && k < maxlen && (uint8_t)sn[k] == (uint8_t)name[k])
            ++k;
        if (name[k] || k >= maxlen || sn[k])
            continue;
        out->offset = nv_rd64(s + 0x18);
        out->size = nv_rd64(s + 0x20);
        out->found = nv_fits(len, out->offset, out->size);
        found = out->found;
        break;
    }
    free(strs);
    free(sects);
    return found;
}

struct nv_mnt_list {
    char names[16][64];
    int count;
};

static int nv_mnt_filldir(void *ctx, const char *name, unsigned int name_len,
                          vfs_ino_t ino, uint32_t type, uint64_t pos)
{
    struct nv_mnt_list *l = (struct nv_mnt_list *)ctx;
    (void)ino;
    (void)pos;
    if (type != DT_DIR || l->count >= 16)
        return 0;
    if (name_len >= sizeof(l->names[0]))
        name_len = sizeof(l->names[0]) - 1;
    memcpy(l->names[l->count], name, name_len);
    l->names[l->count][name_len] = 0;
    if (strcmp(l->names[l->count], ".") && strcmp(l->names[l->count], ".."))
        ++l->count;
    return 0;
}

static int nv_try_open(const char *prefix, const char *relpath)
{
    char path[256];
    size_t k = 0;
    if (prefix) {
        for (const char *c = prefix; *c && k < sizeof(path) - 2; ++c)
            path[k++] = *c;
    }
    path[k++] = '/';
    for (const char *c = relpath; *c && k < sizeof(path) - 1; ++c)
        path[k++] = *c;
    path[k] = 0;
    return vfs_open(path, O_RDONLY, 0);
}

int nvidia_fw_open(const char *relpath)
{
    /* Явный каталог прошивок из cmdline limine: nvfw=<база> (каталог
       firmware/ внутри) или nvfw=<.../firmware/nvidia> напрямую.
       Пробуем первым: ESP может не быть смонтирован как корень, а
       флешка с прошивкой видна как /mnt/<имя>. */
    const char *cmd = bootcmd_cmdline();
    if (cmd) {
        const char *p = strstr(cmd, "nvfw=");
        if (p) {
            char dir[128];
            size_t k = 0;
            for (p += 5; *p && *p != ' ' && k < sizeof(dir) - 1; ++p)
                dir[k++] = *p;
            dir[k] = 0;
            if (k) {
                int fd = nv_try_open(dir, relpath);
                if (fd >= 0)
                    return fd;
                const char *sfx = "/firmware/nvidia";
                size_t dl = strlen(dir), sl = strlen(sfx);
                if (dl > sl && strcmp(dir + dl - sl, sfx) == 0 &&
                    strncmp(relpath, "firmware/nvidia/", 16) == 0) {
                    fd = nv_try_open(dir, relpath + 16);
                    if (fd >= 0)
                        return fd;
                }
            }
        }
    }
    int fd = nv_try_open("", relpath);
    if (fd >= 0)
        return fd;
    fd = nv_try_open("/osdata", relpath);
    if (fd >= 0)
        return fd;
    struct nv_mnt_list l;
    memset(&l, 0, sizeof(l));
    int dfd = vfs_open("/mnt", O_RDONLY | O_DIRECTORY, 0);
    if (dfd < 0)
        return -1;
    vfs_iterate(dfd, &l, nv_mnt_filldir);
    vfs_close(dfd);
    for (int i = 0; i < l.count; ++i) {
        char prefix[80];
        const char *add = "/mnt/";
        size_t k = 0;
        for (const char *c = add; *c; ++c)
            prefix[k++] = *c;
        for (const char *c = l.names[i]; *c && k < sizeof(prefix) - 1; ++c)
            prefix[k++] = *c;
        prefix[k] = 0;
        fd = nv_try_open(prefix, relpath);
        if (fd >= 0)
            return fd;
    }
    return -1;
}

bool nvidia_fw_present(const char *relpath)
{
    uint64_t sz = 0;
    if (boot_module_find(relpath, &sz) && sz)
        return true;
    int fd = nvidia_fw_open(relpath);
    if (fd >= 0) {
        vfs_close(fd);
        return true;
    }
    return false;
}

uint8_t *nvidia_fw_load(const char *relpath, uint64_t *size_out)
{
    if (size_out)
        *size_out = 0;
    /* Limine-модуль: прошивка уже в ОЗУ (boot():/firmware/nvidia/...),
       VFS и корень не нужны; VFS-пути ниже - фолбэк. Копию в malloc НЕ
       делаем: 61 МБ одним malloc не выделяется (для крупных блоков malloc
       идёт в PMM, а столько контигуальных страниц там нет), а память
       модуля и так резидентна и принадлежит Limine. Возвращаем указатель
       как есть; владелец освобождения - nvidia_fw_free (no-op для модуля). */
    uint64_t msize = 0;
    const uint8_t *mdata = boot_module_find(relpath, &msize);
    if (mdata && msize && msize <= (64ull << 20)) {
        if (size_out)
            *size_out = msize;
        kprintf(0, "[nvidia] прошивка %s из limine-модуля: %llu байт\r\n",
                relpath, (unsigned long long)msize);
        return (uint8_t *)mdata;
    }
    int fd = nvidia_fw_open(relpath);
    if (fd < 0)
        return NULL;
    struct vfs_stat st;
    memset(&st, 0, sizeof(st));
    if (vfs_fstat(fd, &st) != 0 || st.size == 0 || st.size > (64ull << 20)) {
        vfs_close(fd);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)st.size);
    if (!buf) {
        kprintf(0, "[nvidia] malloc %llu байт под %s не удался\r\n",
                (unsigned long long)st.size, relpath);
        vfs_close(fd);
        return NULL;
    }
    uint64_t got = 0;
    while (got < st.size) {
        uint32_t want = (st.size - got) > 65536 ? 65536
                                                 : (uint32_t)(st.size - got);
        ssize_t n = vfs_read(fd, buf + got, want);
        if (n <= 0) {
            free(buf);
            vfs_close(fd);
            return NULL;
        }
        got += (uint64_t)n;
    }
    vfs_close(fd);
    if (size_out)
        *size_out = st.size;
    kprintf(0, "[nvidia] прошивка %s: %llu байт\r\n", relpath,
            (unsigned long long)st.size);
    return buf;
}

/* Освободить результат nvidia_fw_load: модульный буфер - no-op (память
   Limine), VFS-копия - обычный free. */
void nvidia_fw_free(uint8_t *p)
{
    if (!p)
        return;
    if (boot_is_module_base(p))
        return;
    free(p);
}
