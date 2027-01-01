#include <elf/elf.h>
#include <fs/vfs.h>
#include <mm/malloc.h>
#include <mm/pmm.h>
#include <memory.h>
#include <string.h>
#include <errno.h>
#include <klog.h>

#define ELF_MAX_OBJS      64
#define ELF_PATH_MAX      256
#define ELF_NAME_MAX      128
#define ELF_MAX_NEEDED    32
#define ELF_COPY_BUF      65536

struct loaded_obj {
    char path[ELF_PATH_MAX];
    char soname[ELF_NAME_MAX];
    char interp_path[ELF_PATH_MAX];
    uint64_t base;
    uint64_t entry;
    struct elf64_ehdr ehdr;
    struct elf64_phdr *phdrs;
    uint64_t phnum;
    uint64_t phdr_va;
    uint64_t minva;
    uint64_t maxva;
    uint64_t dyn_va;
    uint64_t symtab_va;
    uint64_t strtab_va;
    uint64_t strsz;
    uint64_t hash_va;
    uint64_t gnu_hash_va;
    uint64_t rela_va;
    uint64_t relasz;
    uint64_t relaent;
    uint64_t rel_va;
    uint64_t relsz;
    uint64_t relent;
    uint64_t jmprel_va;
    uint64_t pltrelsz;
    uint32_t pltrel_type;
    uint64_t relr_va;
    uint64_t relrsz;
    uint64_t pltgot_va;
    char rpath[ELF_PATH_MAX];
    char needed[ELF_MAX_NEEDED][ELF_NAME_MAX];
    int nneeded;
    bool has_tls;
    uint64_t tls_vaddr;
    uint64_t tls_filesz;
    uint64_t tls_memsz;
    uint64_t tls_align;
    uint64_t tls_modid;
    uint64_t tls_block_off;
    uint64_t symcount;
    bool symcount_done;
};

struct elf_ctx {
    struct process *p;
    struct loaded_obj *objs[ELF_MAX_OBJS];
    int nobjs;
    struct loaded_obj *exe;
    struct loaded_obj *interp;
    uint64_t tls_total;
    uint64_t tls_block_va;
    uint64_t fs_base;
};

static uint64_t page_down(uint64_t v)
{
    return v & ~(PAGE_SIZE - 1);
}

static uint64_t page_up(uint64_t v)
{
    return (v + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
}

static uint64_t align_up_to(uint64_t v, uint64_t a)
{
    if (a <= 1)
        return v;
    return (v + a - 1) & ~(a - 1);
}

static int va_rw(struct process *p, uint64_t va, void *buf, uint64_t len,
                 bool write)
{
    uint8_t *b = (uint8_t *)buf;
    while (len > 0) {
        uint64_t off = va & (PAGE_SIZE - 1);
        uint64_t chunk = PAGE_SIZE - off;
        if (chunk > len)
            chunk = len;
        void *k = process_kva(p, va - off);
        if (!k)
            return -EFAULT;
        uint8_t *kp = (uint8_t *)k + off;
        if (write)
            memcpy(kp, b, chunk);
        else
            memcpy(b, kp, chunk);
        va += chunk;
        b += chunk;
        len -= chunk;
    }
    return 0;
}

static int va_read(struct process *p, uint64_t va, void *buf, uint64_t len)
{
    return va_rw(p, va, buf, len, false);
}

static int va_write(struct process *p, uint64_t va, const void *buf,
                    uint64_t len)
{
    return va_rw(p, va, (void *)buf, len, true);
}

static uint64_t va_rd64(struct process *p, uint64_t va)
{
    uint64_t v = 0;
    va_read(p, va, &v, 8);
    return v;
}

static uint32_t va_rd32(struct process *p, uint64_t va)
{
    uint32_t v = 0;
    va_read(p, va, &v, 4);
    return v;
}

static void va_wr64(struct process *p, uint64_t va, uint64_t v)
{
    va_write(p, va, &v, 8);
}

static void va_wr32(struct process *p, uint64_t va, uint32_t v)
{
    va_write(p, va, &v, 4);
}

static void va_wr16(struct process *p, uint64_t va, uint16_t v)
{
    va_write(p, va, &v, 2);
}

static void va_wr8(struct process *p, uint64_t va, uint8_t v)
{
    va_write(p, va, &v, 1);
}

static int file_read_at(int fd, uint64_t off, void *buf, uint64_t len)
{
    uint8_t *b = (uint8_t *)buf;
    if (vfs_lseek(fd, (int64_t)off, SEEK_SET) < 0)
        return -EINVAL;
    while (len > 0) {
        ssize_t r = vfs_read(fd, b, len);
        if (r < 0)
            return (int)r;
        if (r == 0)
            return -EIO;
        b += (uint64_t)r;
        len -= (uint64_t)r;
    }
    return 0;
}

static bool va_to_fileoff(struct loaded_obj *obj, uint64_t va_abs,
                          uint64_t *off_out)
{
    uint64_t va = va_abs - obj->base;
    for (uint64_t i = 0; i < obj->phnum; i++) {
        struct elf64_phdr *ph = &obj->phdrs[i];
        if (ph->p_type != PT_LOAD)
            continue;
        if (va >= ph->p_vaddr && va < ph->p_vaddr + ph->p_filesz) {
            *off_out = ph->p_offset + (va - ph->p_vaddr);
            return true;
        }
    }
    return false;
}

static int obj_read_string(struct loaded_obj *obj, int fd, uint64_t strtab_off,
                           uint32_t name_off, char *out, size_t cap)
{
    if (cap == 0)
        return -EINVAL;
    out[0] = 0;
    if (name_off >= obj->strsz && obj->strsz)
        return -EINVAL;
    uint64_t max = 4096;
    uint8_t *tmp = (uint8_t *)malloc(max);
    if (!tmp)
        return -ENOMEM;
    uint64_t want = obj->strsz ? obj->strsz - name_off : max;
    if (want > max)
        want = max;
    int r = file_read_at(fd, strtab_off + name_off, tmp, want);
    if (r != 0) {
        free(tmp);
        return r;
    }
    tmp[want - 1] = 0;
    size_t n = strlen((const char *)tmp);
    if (n >= cap)
        n = cap - 1;
    memcpy(out, tmp, n);
    out[n] = 0;
    free(tmp);
    return 0;
}

static uint64_t obj_phdr_va(struct loaded_obj *obj)
{
    for (uint64_t i = 0; i < obj->phnum; i++) {
        struct elf64_phdr *ph = &obj->phdrs[i];
        if (ph->p_type == PT_PHDR)
            return obj->base + ph->p_vaddr;
    }
    uint64_t off = obj->ehdr.e_phoff;
    for (uint64_t i = 0; i < obj->phnum; i++) {
        struct elf64_phdr *ph = &obj->phdrs[i];
        if (ph->p_type != PT_LOAD)
            continue;
        if (off >= ph->p_offset &&
            off < ph->p_offset + ph->p_filesz)
            return obj->base + ph->p_vaddr + (off - ph->p_offset);
    }
    return obj->base + off;
}

/* ВРЕМЕННАЯ диагностика: сравнить байты в точке входа с файлом. */
static void elf_diag_entry(struct elf_ctx *ctx, struct loaded_obj *obj,
                           const char *tag)
{
    uint8_t mem[8] = {0}, file[8] = {0};
    uint64_t off = 0;
    int r = va_read(ctx->p, obj->entry, mem, 8);
    bool ok = va_to_fileoff(obj, obj->entry, &off);
    int fd = vfs_open(obj->path, O_RDONLY, 0);
    int fr = -1;
    if (fd >= 0 && ok)
        fr = file_read_at(fd, off, file, 8);
    if (fd >= 0)
        vfs_close(fd);
    uint64_t mem64 = 0, file64 = 0;
    memcpy(&mem64, mem, 8);
    memcpy(&file64, file, 8);
    klog_loginfo("[elf-diag] %s %s entry=0x%llx r=%d ok=%d fr=%d off=0x%llx mem=0x%llx file=0x%llx\n\r",
                 tag, obj->path, (unsigned long long)obj->entry, r, (int)ok,
                 fr, (unsigned long long)off,
                 (unsigned long long)mem64, (unsigned long long)file64);
}

static int load_one(struct elf_ctx *ctx, const char *path, bool is_exe,
                    struct loaded_obj **out)
{
    struct process *p = ctx->p;
    int fd = vfs_open(path, O_RDONLY, 0);
    if (fd < 0)
        return fd;
    struct loaded_obj *obj =
        (struct loaded_obj *)calloc(1, sizeof(*obj));
    if (!obj) {
        vfs_close(fd);
        return -ENOMEM;
    }
    strncpy(obj->path, path, sizeof(obj->path) - 1);
    obj->pltrel_type = DT_RELA;
    obj->relaent = sizeof(struct elf64_rela);
    obj->relent = sizeof(struct elf64_rel);
    int r = file_read_at(fd, 0, &obj->ehdr, sizeof(obj->ehdr));
    if (r != 0)
        goto fail;
    if (obj->ehdr.e_magic != ELF_MAGIC || obj->ehdr.e_class != ELFCLASS64 ||
        obj->ehdr.e_data != ELFDATA2LSB || obj->ehdr.e_machine != EM_X86_64 ||
        obj->ehdr.e_type == ET_REL) {
        r = -ENOEXEC;
        goto fail;
    }
    uint64_t phnum = obj->ehdr.e_phnum;
    if (phnum == 0 || phnum > 1024) {
        r = -ENOEXEC;
        goto fail;
    }
    obj->phnum = phnum;
    obj->phdrs = (struct elf64_phdr *)malloc(phnum * sizeof(struct elf64_phdr));
    if (!obj->phdrs) {
        r = -ENOMEM;
        goto fail;
    }
    r = file_read_at(fd, obj->ehdr.e_phoff, obj->phdrs,
                     phnum * sizeof(struct elf64_phdr));
    if (r != 0)
        goto fail;
    uint64_t minva = UINT64_MAX, maxva = 0, maxalign = PAGE_SIZE;
    uint64_t dyn_off = 0, dyn_filesz = 0;
    bool has_load = false;
    for (uint64_t i = 0; i < phnum; i++) {
        struct elf64_phdr *ph = &obj->phdrs[i];
        if (ph->p_type == PT_LOAD) {
            has_load = true;
            if (ph->p_vaddr < minva)
                minva = ph->p_vaddr;
            if (ph->p_vaddr + ph->p_memsz > maxva)
                maxva = ph->p_vaddr + ph->p_memsz;
            if (ph->p_align > maxalign)
                maxalign = ph->p_align;
        } else if (ph->p_type == PT_DYNAMIC) {
            dyn_off = ph->p_offset;
            dyn_filesz = ph->p_filesz;
            obj->dyn_va = ph->p_vaddr;
        } else if (ph->p_type == PT_TLS) {
            obj->has_tls = true;
            obj->tls_vaddr = ph->p_vaddr;
            obj->tls_filesz = ph->p_filesz;
            obj->tls_memsz = ph->p_memsz;
            obj->tls_align = ph->p_align ? ph->p_align : 1;
        } else if (ph->p_type == PT_INTERP) {
            uint64_t sz = ph->p_filesz;
            if (sz >= sizeof(obj->interp_path))
                sz = sizeof(obj->interp_path) - 1;
            if (sz > 0) {
                r = file_read_at(fd, ph->p_offset, obj->interp_path, sz);
                if (r != 0)
                    goto fail;
                obj->interp_path[sz] = 0;
            }
        }
    }
    if (!has_load) {
        r = -ENOEXEC;
        goto fail;
    }
    obj->minva = minva;
    obj->maxva = maxva;
    if (obj->ehdr.e_type == ET_DYN) {
        if (is_exe) {
            obj->base = PROCESS_LIB_BASE;
        } else {
            uint64_t al = maxalign;
            if (al > 0x200000ULL)
                al = 0x200000ULL;
            obj->base = align_up_to(p->lib_next, al);
        }
        uint64_t end = align_up_to(obj->base + maxva, PAGE_SIZE) + PAGE_SIZE;
        if (end > p->lib_next)
            p->lib_next = end;
    } else {
        obj->base = 0;
    }
    obj->entry = obj->base + obj->ehdr.e_entry;
    obj->phdr_va = obj_phdr_va(obj);
    {
        uint64_t map_start = obj->base + page_down(minva);
        uint64_t map_end = obj->base + page_up(maxva);
        uint64_t got = process_anon_map(p, map_start, map_end - map_start,
                                        PROT_READ | PROT_WRITE,
                                        MAP_FIXED | MAP_PRIVATE);
        if (!got) {
            r = -ENOMEM;
            goto fail;
        }
    }
    {
        uint8_t *buf = (uint8_t *)malloc(ELF_COPY_BUF);
        if (!buf) {
            r = -ENOMEM;
            goto fail;
        }
        for (uint64_t i = 0; i < phnum; i++) {
            struct elf64_phdr *ph = &obj->phdrs[i];
            if (ph->p_type != PT_LOAD || ph->p_filesz == 0)
                continue;
            uint64_t done = 0;
            while (done < ph->p_filesz) {
                uint64_t chunk = ph->p_filesz - done;
                if (chunk > ELF_COPY_BUF)
                    chunk = ELF_COPY_BUF;
                r = file_read_at(fd, ph->p_offset + done, buf, chunk);
                if (r != 0)
                    break;
                r = va_write(p, obj->base + ph->p_vaddr + done, buf, chunk);
                if (r != 0)
                    break;
                done += chunk;
            }
            if (r != 0) {
                free(buf);
                goto fail;
            }
        }
        free(buf);
    }
    if (dyn_filesz > 0) {
        uint64_t ndyn = dyn_filesz / sizeof(struct elf64_dyn);
        struct elf64_dyn *dyns = (struct elf64_dyn *)malloc(
            ndyn * sizeof(struct elf64_dyn));
        if (!dyns) {
            r = -ENOMEM;
            goto fail;
        }
        r = file_read_at(fd, dyn_off, dyns,
                         ndyn * sizeof(struct elf64_dyn));
        if (r != 0) {
            free(dyns);
            goto fail;
        }
        obj->dyn_va += obj->base;
        uint32_t needed_off[ELF_MAX_NEEDED];
        uint32_t soname_off = 0;
        uint32_t rpath_off = 0;
        bool has_soname = false, has_rpath = false;
        for (uint64_t i = 0; i < ndyn; i++) {
            int64_t tag = dyns[i].d_tag;
            uint64_t val = dyns[i].d_un.d_val;
            switch (tag) {
            case DT_STRTAB: obj->strtab_va = val + obj->base; break;
            case DT_STRSZ: obj->strsz = val; break;
            case DT_SYMTAB: obj->symtab_va = val + obj->base; break;
            case DT_HASH: obj->hash_va = val + obj->base; break;
            case DT_GNU_HASH: obj->gnu_hash_va = val + obj->base; break;
            case DT_RELA: obj->rela_va = val + obj->base; break;
            case DT_RELASZ: obj->relasz = val; break;
            case DT_RELAENT: obj->relaent = val; break;
            case DT_REL: obj->rel_va = val + obj->base; break;
            case DT_RELSZ: obj->relsz = val; break;
            case DT_RELENT: obj->relent = val; break;
            case DT_JMPREL: obj->jmprel_va = val + obj->base; break;
            case DT_PLTRELSZ: obj->pltrelsz = val; break;
            case DT_PLTREL: obj->pltrel_type = (uint32_t)val; break;
            case DT_PLTGOT: obj->pltgot_va = val + obj->base; break;
            case DT_RELR: obj->relr_va = val + obj->base; break;
            case DT_RELRSZ: obj->relrsz = val; break;
            case DT_NEEDED:
                if (obj->nneeded < ELF_MAX_NEEDED)
                    needed_off[obj->nneeded++] = (uint32_t)val;
                break;
            case DT_SONAME: soname_off = (uint32_t)val; has_soname = true; break;
            case DT_RPATH:
            case DT_RUNPATH:
                rpath_off = (uint32_t)val;
                has_rpath = true;
                break;
            default:
                break;
            }
        }
        free(dyns);
        uint64_t strtab_off = 0;
        if (obj->strtab_va && va_to_fileoff(obj, obj->strtab_va, &strtab_off)) {
            if (has_soname)
                obj_read_string(obj, fd, strtab_off, soname_off, obj->soname,
                                sizeof(obj->soname));
            if (has_rpath)
                obj_read_string(obj, fd, strtab_off, rpath_off, obj->rpath,
                                sizeof(obj->rpath));
            for (int i = 0; i < obj->nneeded; i++) {
                obj_read_string(obj, fd, strtab_off, needed_off[i],
                                obj->needed[i], sizeof(obj->needed[i]));
            }
        }
    }
    vfs_close(fd);
    if (ctx->nobjs < ELF_MAX_OBJS)
        ctx->objs[ctx->nobjs++] = obj;
    *out = obj;
    return 0;

fail:
    vfs_close(fd);
    if (obj->phdrs)
        free(obj->phdrs);
    free(obj);
    return r < 0 ? r : -ENOEXEC;
}

static void obj_count_symbols(struct elf_ctx *ctx, struct loaded_obj *obj)
{
    if (obj->symcount_done)
        return;
    obj->symcount_done = true;
    obj->symcount = 0;
    struct process *p = ctx->p;
    if (obj->hash_va) {
        obj->symcount = va_rd32(p, obj->hash_va + 4);
        return;
    }
    if (obj->gnu_hash_va) {
        uint64_t gh = obj->gnu_hash_va;
        uint32_t nbuckets = va_rd32(p, gh);
        uint32_t symoffset = va_rd32(p, gh + 4);
        uint32_t bloom_size = va_rd32(p, gh + 8);
        uint64_t buckets_va = gh + 16 + (uint64_t)bloom_size * 8;
        uint64_t chain_va = buckets_va + (uint64_t)nbuckets * 4;
        uint32_t maxsym = symoffset;
        for (uint32_t i = 0; i < nbuckets; i++) {
            uint32_t b = va_rd32(p, buckets_va + (uint64_t)i * 4);
            if (b < symoffset || b == 0)
                continue;
            uint64_t cv = chain_va + (uint64_t)(b - symoffset) * 4;
            uint32_t idx = b;
            for (uint32_t guard = 0; guard < 0x1000000u; guard++) {
                uint32_t v = va_rd32(p, cv);
                idx++;
                cv += 4;
                if (v & 1)
                    break;
            }
            if (idx - 1 > maxsym)
                maxsym = idx - 1;
        }
        obj->symcount = maxsym + 1;
    }
}

static int obj_read_sym(struct elf_ctx *ctx, struct loaded_obj *obj,
                        uint32_t idx, struct elf64_sym *out)
{
    if (!obj->symtab_va)
        return -EINVAL;
    uint64_t va = obj->symtab_va + (uint64_t)idx * sizeof(struct elf64_sym);
    return va_read(ctx->p, va, out, sizeof(*out));
}

static int obj_read_str(struct elf_ctx *ctx, struct loaded_obj *obj,
                        uint32_t name_off, char *out, size_t cap)
{
    if (!obj->strtab_va || cap == 0)
        return -EINVAL;
    out[0] = 0;
    uint64_t max = 256;
    char tmp[256];
    int r = va_read(ctx->p, obj->strtab_va + name_off, tmp, max);
    if (r != 0)
        return r;
    tmp[max - 1] = 0;
    size_t n = strlen(tmp);
    if (n >= cap)
        n = cap - 1;
    memcpy(out, tmp, n);
    out[n] = 0;
    return 0;
}

static bool obj_find_export(struct elf_ctx *ctx, struct loaded_obj *obj,
                            const char *name, struct elf64_sym *sym_out)
{
    obj_count_symbols(ctx, obj);
    char nm[ELF_NAME_MAX];
    for (uint64_t i = 1; i < obj->symcount; i++) {
        struct elf64_sym sym;
        if (obj_read_sym(ctx, obj, (uint32_t)i, &sym) != 0)
            continue;
        uint8_t bind = elf64_st_bind(sym.st_info);
        if (bind != STB_GLOBAL && bind != STB_WEAK && bind != STB_GNU_UNIQUE)
            continue;
        if (sym.st_shndx == SHN_UNDEF)
            continue;
        if ((sym.st_other & 3) != STV_DEFAULT)
            continue;
        if (obj_read_str(ctx, obj, sym.st_name, nm, sizeof(nm)) != 0)
            continue;
        if (strcmp(nm, name) == 0) {
            if (sym_out)
                *sym_out = sym;
            return true;
        }
    }
    return false;
}

static bool ctx_obj_loaded(struct elf_ctx *ctx, const char *name)
{
    const char *base = strrchr(name, '/');
    base = base ? base + 1 : name;
    for (int i = 0; i < ctx->nobjs; i++) {
        struct loaded_obj *o = ctx->objs[i];
        if (o->soname[0] && strcmp(o->soname, name) == 0)
            return true;
        if (o->soname[0] && strcmp(o->soname, base) == 0)
            return true;
        const char *ob = strrchr(o->path, '/');
        ob = ob ? ob + 1 : o->path;
        if (strcmp(ob, base) == 0)
            return true;
    }
    return false;
}

static void join_path(char *out, size_t cap, const char *dir, const char *name)
{
    size_t n = 0;
    while (dir[n] && n < cap - 1) {
        out[n] = dir[n];
        n++;
    }
    if (n > 0 && out[n - 1] != '/' && n < cap - 1)
        out[n++] = '/';
    size_t m = 0;
    while (name[m] && n < cap - 1)
        out[n++] = name[m++];
    out[n] = 0;
}

static int resolve_needed(struct elf_ctx *ctx, struct loaded_obj *obj);

static int try_load_named(struct elf_ctx *ctx, const char *path,
                          struct loaded_obj **out)
{
    if (ctx_obj_loaded(ctx, path))
        return 0;
    return load_one(ctx, path, false, out);
}

static int load_needed_one(struct elf_ctx *ctx, struct loaded_obj *obj,
                           const char *name)
{
    if (ctx_obj_loaded(ctx, name))
        return 0;
    if (strchr(name, '/')) {
        struct loaded_obj *o = NULL;
        int r = try_load_named(ctx, name, &o);
        if (r == 0 && o)
            resolve_needed(ctx, o);
        return r;
    }
    char cand[ELF_PATH_MAX];
    if (obj->rpath[0]) {
        const char *rp = obj->rpath;
        while (*rp) {
            const char *colon = strchr(rp, ':');
            size_t dlen = colon ? (size_t)(colon - rp) : strlen(rp);
            if (dlen > 0 && dlen < 200) {
                char dir[ELF_PATH_MAX];
                memcpy(dir, rp, dlen);
                dir[dlen] = 0;
                join_path(cand, sizeof(cand), dir, name);
                struct loaded_obj *o = NULL;
                int err = try_load_named(ctx, cand, &o);
                if (err == 0 && o) {
                    resolve_needed(ctx, o);
                    return 0;
                }
            }
            if (!colon)
                break;
            rp = colon + 1;
        }
    }
    static const char *sysdirs[] = {
        "/lib", "/usr/lib", "/lib64", "/usr/local/lib",
    };
    for (size_t i = 0; i < sizeof(sysdirs) / sizeof(sysdirs[0]); i++) {
        join_path(cand, sizeof(cand), sysdirs[i], name);
        struct loaded_obj *o = NULL;
        int r = try_load_named(ctx, cand, &o);
        if (r == 0 && o) {
            resolve_needed(ctx, o);
            return 0;
        }
    }
    klog_loginfo("[elf] library not found: %s\n\r", name);
    return -ENOENT;
}

static int resolve_needed(struct elf_ctx *ctx, struct loaded_obj *obj)
{
    for (int i = 0; i < obj->nneeded; i++)
        load_needed_one(ctx, obj, obj->needed[i]);
    return 0;
}

struct sym_result {
    uint64_t value;
    struct loaded_obj *def;
    struct elf64_sym sym;
    bool found;
};

static void resolve_symbol(struct elf_ctx *ctx, struct loaded_obj *obj,
                           uint32_t symidx, struct sym_result *res)
{
    memset(res, 0, sizeof(*res));
    if (symidx == 0)
        return;
    struct elf64_sym sym;
    if (obj_read_sym(ctx, obj, symidx, &sym) != 0)
        return;
    res->sym = sym;
    uint8_t bind = elf64_st_bind(sym.st_info);
    if (bind == STB_LOCAL) {
        res->value = obj->base + sym.st_value;
        res->def = obj;
        res->found = sym.st_shndx != SHN_UNDEF;
        return;
    }
    char name[ELF_NAME_MAX];
    if (obj_read_str(ctx, obj, sym.st_name, name, sizeof(name)) != 0)
        return;
    for (int i = 0; i < ctx->nobjs; i++) {
        struct elf64_sym dsym;
        if (obj_find_export(ctx, ctx->objs[i], name, &dsym)) {
            res->def = ctx->objs[i];
            res->sym = dsym;
            res->value = ctx->objs[i]->base + dsym.st_value;
            res->found = true;
            return;
        }
    }
    res->value = 0;
    res->found = false;
}

static void apply_one_reloc(struct elf_ctx *ctx, struct loaded_obj *obj,
                            uint32_t type, uint64_t loc, uint32_t symidx,
                            int64_t addend)
{
    struct process *p = ctx->p;
    struct sym_result sr;
    switch (type) {
    case R_X86_64_NONE:
        break;
    case R_X86_64_64:
        resolve_symbol(ctx, obj, symidx, &sr);
        va_wr64(p, loc, sr.value + (uint64_t)addend);
        break;
    case R_X86_64_PC32:
    case R_X86_64_PLT32:
        resolve_symbol(ctx, obj, symidx, &sr);
        va_wr32(p, loc, (uint32_t)(sr.value + (uint64_t)addend - loc));
        break;
    case R_X86_64_32:
    case R_X86_64_32S:
        resolve_symbol(ctx, obj, symidx, &sr);
        va_wr32(p, loc, (uint32_t)(sr.value + (uint64_t)addend));
        break;
    case R_X86_64_16:
        resolve_symbol(ctx, obj, symidx, &sr);
        va_wr16(p, loc, (uint16_t)(sr.value + (uint64_t)addend));
        break;
    case R_X86_64_PC16:
        resolve_symbol(ctx, obj, symidx, &sr);
        va_wr16(p, loc, (uint16_t)(sr.value + (uint64_t)addend - loc));
        break;
    case R_X86_64_8:
        resolve_symbol(ctx, obj, symidx, &sr);
        va_wr8(p, loc, (uint8_t)(sr.value + (uint64_t)addend));
        break;
    case R_X86_64_PC8:
        resolve_symbol(ctx, obj, symidx, &sr);
        va_wr8(p, loc, (uint8_t)(sr.value + (uint64_t)addend - loc));
        break;
    case R_X86_64_COPY: {
        struct elf64_sym self_sym;
        uint64_t size = 0;
        if (obj_read_sym(ctx, obj, symidx, &self_sym) == 0)
            size = self_sym.st_size;
        resolve_symbol(ctx, obj, symidx, &sr);
        if (sr.def && size) {
            uint8_t *tmp = (uint8_t *)malloc(size > 65536 ? 65536 : size);
            if (tmp) {
                uint64_t done = 0;
                while (done < size) {
                    uint64_t chunk = size - done;
                    if (chunk > 65536)
                        chunk = 65536;
                    if (va_read(p, sr.value + done, tmp, chunk) != 0)
                        break;
                    if (va_write(p, loc + done, tmp, chunk) != 0)
                        break;
                    done += chunk;
                }
                free(tmp);
            }
        }
        break;
    }
    case R_X86_64_GLOB_DAT:
    case R_X86_64_JUMP_SLOT:
        resolve_symbol(ctx, obj, symidx, &sr);
        va_wr64(p, loc, sr.value);
        break;
    case R_X86_64_RELATIVE:
    case R_X86_64_IRELATIVE:
        va_wr64(p, loc, obj->base + (uint64_t)addend);
        break;
    case R_X86_64_GOTPCREL:
    case R_X86_64_GOTPCRELX:
    case R_X86_64_REX_GOTPCRELX:
        resolve_symbol(ctx, obj, symidx, &sr);
        va_wr32(p, loc, (uint32_t)(sr.value + (uint64_t)addend - loc));
        break;
    case R_X86_64_DTPMOD64:
        resolve_symbol(ctx, obj, symidx, &sr);
        va_wr64(p, loc, sr.def ? sr.def->tls_modid : obj->tls_modid);
        break;
    case R_X86_64_DTPOFF64:
    case R_X86_64_DTPOFF32: {
        resolve_symbol(ctx, obj, symidx, &sr);
        uint64_t off = 0;
        if (sr.def)
            off = sr.def->tls_block_off + (sr.sym.st_value - sr.def->tls_vaddr);
        if (type == R_X86_64_DTPOFF64)
            va_wr64(p, loc, off);
        else
            va_wr32(p, loc, (uint32_t)off);
        break;
    }
    case R_X86_64_TPOFF64: {
        resolve_symbol(ctx, obj, symidx, &sr);
        int64_t off = 0;
        if (sr.def) {
            uint64_t from_block =
                sr.def->tls_block_off + (sr.sym.st_value - sr.def->tls_vaddr);
            off = (int64_t)from_block - (int64_t)ctx->tls_total;
        }
        va_wr64(p, loc, (uint64_t)off);
        break;
    }
    default: {
        static uint32_t seen_types[256];
        if (type < 256 && !seen_types[type]) {
            seen_types[type] = 1;
            klog_loginfo("[elf] unsupported reloc type %u in %s\n\r", type,
                         obj->path);
        }
        break;
    }
    }
}

static void apply_rela_table(struct elf_ctx *ctx, struct loaded_obj *obj,
                             uint64_t va, uint64_t size)
{
    if (!va || !size)
        return;
    struct process *p = ctx->p;
    uint64_t ent = obj->relaent ? obj->relaent : sizeof(struct elf64_rela);
    uint64_t n = size / ent;
    for (uint64_t i = 0; i < n; i++) {
        struct elf64_rela rel;
        if (va_read(p, va + i * ent, &rel, sizeof(rel)) != 0)
            continue;
        apply_one_reloc(ctx, obj, elf64_r_type(rel.r_info),
                        obj->base + rel.r_offset,
                        elf64_r_sym(rel.r_info), rel.r_addend);
    }
}

static void apply_rel_table(struct elf_ctx *ctx, struct loaded_obj *obj,
                            uint64_t va, uint64_t size)
{
    if (!va || !size)
        return;
    struct process *p = ctx->p;
    uint64_t ent = obj->relent ? obj->relent : sizeof(struct elf64_rel);
    uint64_t n = size / ent;
    for (uint64_t i = 0; i < n; i++) {
        struct elf64_rel rel;
        if (va_read(p, va + i * ent, &rel, sizeof(rel)) != 0)
            continue;
        uint64_t loc = obj->base + rel.r_offset;
        uint32_t type = elf64_r_type(rel.r_info);
        int64_t addend = 0;
        if (type == R_X86_64_64 || type == R_X86_64_GLOB_DAT ||
            type == R_X86_64_JUMP_SLOT)
            addend = (int64_t)va_rd64(p, loc);
        else if (type == R_X86_64_32 || type == R_X86_64_32S)
            addend = (int32_t)va_rd32(p, loc);
        apply_one_reloc(ctx, obj, type, loc, elf64_r_sym(rel.r_info),
                        addend);
    }
}

static void apply_relr_table(struct elf_ctx *ctx, struct loaded_obj *obj)
{
    if (!obj->relr_va || !obj->relrsz)
        return;
    struct process *p = ctx->p;
    uint64_t n = obj->relrsz / 8;
    uint64_t addr = 0;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t w = va_rd64(p, obj->relr_va + i * 8);
        if ((w & 1) == 0) {
            addr = obj->base + w;
            va_wr64(p, addr, va_rd64(p, addr) + obj->base);
        } else {
            uint64_t mask = w >> 1;
            while (mask) {
                if (mask & 1) {
                    addr += 8;
                    va_wr64(p, addr, va_rd64(p, addr) + obj->base);
                }
                mask >>= 1;
            }
        }
    }
}

static void apply_relocations(struct elf_ctx *ctx, struct loaded_obj *obj)
{
    apply_rela_table(ctx, obj, obj->rela_va, obj->relasz);
    apply_rel_table(ctx, obj, obj->rel_va, obj->relsz);
    if (obj->pltrel_type == DT_REL)
        apply_rel_table(ctx, obj, obj->jmprel_va, obj->pltrelsz);
    else
        apply_rela_table(ctx, obj, obj->jmprel_va, obj->pltrelsz);
    apply_relr_table(ctx, obj);
}

static int tls_layout(struct elf_ctx *ctx)
{
    uint64_t total = 0;
    uint64_t modid = 1;
    for (int i = 0; i < ctx->nobjs; i++) {
        struct loaded_obj *o = ctx->objs[i];
        if (!o->has_tls || o->tls_memsz == 0) {
            o->tls_modid = 0;
            continue;
        }
        o->tls_modid = modid++;
        uint64_t al = o->tls_align ? o->tls_align : 1;
        total = align_up_to(total, al);
        o->tls_block_off = total;
        total += o->tls_memsz;
    }
    total = align_up_to(total, 16);
    ctx->tls_total = total;
    ctx->fs_base = 0;
    ctx->tls_block_va = 0;
    if (total == 0)
        return 0;
    uint64_t blk = process_anon_map(ctx->p, 0, total,
                                    PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANONYMOUS);
    if (!blk)
        return -ENOMEM;
    ctx->tls_block_va = blk;
    for (int i = 0; i < ctx->nobjs; i++) {
        struct loaded_obj *o = ctx->objs[i];
        if (!o->has_tls || o->tls_filesz == 0 || !o->tls_modid)
            continue;
        uint8_t *tmp = (uint8_t *)malloc(o->tls_filesz);
        if (!tmp)
            return -ENOMEM;
        int r = va_read(ctx->p, o->base + o->tls_vaddr, tmp, o->tls_filesz);
        if (r == 0)
            r = va_write(ctx->p, blk + o->tls_block_off, tmp, o->tls_filesz);
        free(tmp);
        if (r != 0)
            return r;
    }
    ctx->fs_base = blk + total;
    return 0;
}

static void mprotect_segments(struct elf_ctx *ctx, struct loaded_obj *obj)
{
    for (uint64_t i = 0; i < obj->phnum; i++) {
        struct elf64_phdr *ph = &obj->phdrs[i];
        if (ph->p_type != PT_LOAD)
            continue;
        uint32_t prot = 0;
        if (ph->p_flags & PF_R)
            prot |= PROT_READ;
        if (ph->p_flags & PF_W)
            prot |= PROT_WRITE;
        if (ph->p_flags & PF_X)
            prot |= PROT_EXEC;
        process_mprotect(ctx->p, obj->base + ph->p_vaddr, ph->p_memsz, prot);
    }
}

static int push_stack_str(struct process *p, uint64_t *cursor, const char *s,
                          uint64_t *addr_out)
{
    uint64_t len = strlen(s) + 1;
    if (*cursor < len + 16)
        return -ENOMEM;
    *cursor -= len;
    int r = va_write(p, *cursor, s, len);
    if (r != 0)
        return r;
    *addr_out = *cursor;
    return 0;
}

static int build_stack(struct elf_ctx *ctx, struct loaded_obj *exe,
                       const char *path, char *const argv[],
                       char *const envp[], uint64_t *rsp_out)
{
    struct process *p = ctx->p;
    uint64_t stack_lo = PROCESS_STACK_TOP - PROCESS_STACK_SIZE;
    uint64_t got = process_anon_map(p, stack_lo, PROCESS_STACK_SIZE,
                                    PROT_READ | PROT_WRITE,
                                    MAP_FIXED | MAP_PRIVATE);
    if (!got)
        return -ENOMEM;
    int argc = 0;
    if (argv) {
        while (argv[argc] && argc < 256)
            argc++;
    }
    const char *argv0 = (argc > 0) ? argv[0] : path;
    if (argc == 0)
        argc = 1;
    int envc = 0;
    if (envp) {
        while (envp[envc] && envc < 256)
            envc++;
    }
    uint64_t cursor = PROCESS_STACK_TOP;
    uint64_t argv_ptrs[257];
    uint64_t envp_ptrs[257];
    uint64_t execfn_addr = 0;
    int r = push_stack_str(p, &cursor, path, &execfn_addr);
    if (r != 0)
        return r;
    for (int i = argc - 1; i >= 1; i--) {
        r = push_stack_str(p, &cursor, argv[i], &argv_ptrs[i]);
        if (r != 0)
            return r;
    }
    r = push_stack_str(p, &cursor, argv0, &argv_ptrs[0]);
    if (r != 0)
        return r;
    argv_ptrs[argc] = 0;
    for (int i = envc - 1; i >= 0; i--) {
        r = push_stack_str(p, &cursor, envp[i], &envp_ptrs[i]);
        if (r != 0)
            return r;
    }
    envp_ptrs[envc] = 0;
    uint64_t random_addr = 0;
    {
        uint8_t rnd[16];
        uint64_t seed = sched_get_time_ns() ^ (uint64_t)(uintptr_t)p;
        for (int i = 0; i < 16; i++) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            rnd[i] = (uint8_t)(seed >> 56);
        }
        cursor -= 16;
        r = va_write(p, cursor, rnd, 16);
        if (r != 0)
            return r;
        random_addr = cursor;
    }
    cursor &= ~15ULL;
    struct auxv_pair {
        uint64_t k;
        uint64_t v;
    };
    struct auxv_pair auxv[24];
    int naux = 0;
    uint64_t phnum = exe->ehdr.e_phnum;
#define AUX_ADD(kk, vv) do { auxv[naux].k = (kk); auxv[naux].v = (vv); naux++; } while (0)
    AUX_ADD(AT_PHDR, exe->phdr_va);
    AUX_ADD(AT_PHENT, sizeof(struct elf64_phdr));
    AUX_ADD(AT_PHNUM, phnum);
    AUX_ADD(AT_PAGESZ, PAGE_SIZE);
    AUX_ADD(AT_BASE, ctx->interp ? ctx->interp->base : 0);
    AUX_ADD(AT_FLAGS, 0);
    AUX_ADD(AT_ENTRY, exe->entry);
    AUX_ADD(AT_UID, p->cred.uid);
    AUX_ADD(AT_EUID, p->cred.euid);
    AUX_ADD(AT_GID, p->cred.gid);
    AUX_ADD(AT_EGID, p->cred.egid);
    AUX_ADD(AT_CLKTCK, 100);
    AUX_ADD(AT_HWCAP, 0);
    AUX_ADD(AT_SECURE, 0);
    AUX_ADD(AT_RANDOM, random_addr);
    AUX_ADD(AT_EXECFN, execfn_addr);
    AUX_ADD(AT_NULL, 0);
#undef AUX_ADD
    uint64_t auxv_va = cursor - (uint64_t)naux * 16;
    uint64_t envp_va = auxv_va - (uint64_t)(envc + 1) * 8;
    uint64_t argv_va = envp_va - (uint64_t)(argc + 1) * 8;
    uint64_t rsp = argv_va - 8;
    va_wr64(p, rsp, (uint64_t)argc);
    for (int i = 0; i <= argc; i++)
        va_wr64(p, argv_va + (uint64_t)i * 8, argv_ptrs[i]);
    for (int i = 0; i <= envc; i++)
        va_wr64(p, envp_va + (uint64_t)i * 8, envp_ptrs[i]);
    for (int i = 0; i < naux; i++) {
        va_wr64(p, auxv_va + (uint64_t)i * 16, auxv[i].k);
        va_wr64(p, auxv_va + (uint64_t)i * 16 + 8, auxv[i].v);
    }
    *rsp_out = rsp;
    return 0;
}

int elf_load_image(struct process *p, const char *path, char *const argv[],
                     char *const envp[], uint64_t *entry_out,
                     uint64_t *rsp_out, uint64_t *fs_base_out)
{
    if (!p || !path)
        return -EINVAL;
    process_reset_mm(p);
    if (!p->pml4)
        return -ENOMEM;
    struct elf_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.p = p;
    struct loaded_obj *exe = NULL;
    int r = load_one(&ctx, path, true, &exe);
    if (r != 0)
        return r;
    ctx.exe = exe;
    uint64_t entry = exe->entry;
    if (exe->interp_path[0]) {
        struct loaded_obj *interp = NULL;
        int ir = load_one(&ctx, exe->interp_path, false, &interp);
        if (ir == 0 && interp) {
            ctx.interp = interp;
            entry = interp->entry;
            elf_diag_entry(&ctx, interp, "after-load");
            resolve_needed(&ctx, interp);
        } else {
            klog_loginfo("[elf] interpreter %s unavailable (%d), starting at exe entry\n\r",
                         exe->interp_path, ir);
        }
    }
    resolve_needed(&ctx, exe);
    r = tls_layout(&ctx);
    if (r != 0)
        return r;
    for (int i = 0; i < ctx.nobjs; i++)
        apply_relocations(&ctx, ctx.objs[i]);
    for (int i = 0; i < ctx.nobjs; i++)
        mprotect_segments(&ctx, ctx.objs[i]);
    if (ctx.interp)
        elf_diag_entry(&ctx, ctx.interp, "before-stack");
    uint64_t rsp = 0;
    r = build_stack(&ctx, exe, path, argv, envp, &rsp);
    if (r != 0)
        return r;
    strncpy(p->exepath, path, sizeof(p->exepath) - 1);
    p->entry = exe->entry;
    p->brk_start = page_up(exe->base + exe->maxva);
    p->brk_cur = p->brk_start;
    klog_loginfo("[elf] loaded %s entry=0x%llx bias=0x%llx objs=%d\n\r",
                 path, (unsigned long long)entry,
                 (unsigned long long)exe->base, ctx.nobjs);
    if (entry_out)
        *entry_out = entry;
    if (rsp_out)
        *rsp_out = rsp;
    if (fs_base_out)
        *fs_base_out = ctx.fs_base;
    return 0;
}

int elf_exec(struct process *p, const char *path, char *const argv[],
             char *const envp[])
{
    uint64_t entry = 0, rsp = 0, fs_base = 0;
    int r = elf_load_image(p, path, argv, envp, &entry, &rsp, &fs_base);
    if (r != 0)
        return r;
    uint64_t tid = sched_spawn_user(p, entry, rsp, fs_base);
    if (!tid)
        return -ENOMEM;
    process_set_pid(p, tid);
    return 0;
}
