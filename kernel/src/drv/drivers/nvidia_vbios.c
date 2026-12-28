// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
#include <drv/nvidia.h>
#include <string.h>

#define NV_ROM_BLOCK        512u
#define NV_MAX_BLOCKS       16
#define NV_BIT_TOKEN_FALCON 0x70u
#define NV_APP_FWSEC_PROD   0x85u

static uint32_t nv_rd16(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t nv_rd32(const uint8_t *p)
{
    return nv_rd16(p) | (nv_rd16(p + 2) << 16);
}

static bool nv_tag(const uint8_t *p, const char *s)
{
    return p[0] == (uint8_t)s[0] && p[1] == (uint8_t)s[1] &&
           p[2] == (uint8_t)s[2] && p[3] == (uint8_t)s[3];
}

static bool nv_fits(uint32_t len, uint32_t off, uint32_t size)
{
    return off <= len && size <= len - off;
}

void nvidia_walk_rom(const uint8_t *rom, uint32_t len,
                     struct nvidia_rom_layout *out)
{
    const uint32_t ROM_HEADER = 0x1A, PCIR_SIZE = 0x18, NPDE_SIZE = 0x0B;
    memset(out, 0, sizeof(*out));
    uint32_t off = 0;
    while (out->count < NV_MAX_BLOCKS) {
        if (!nv_fits(len, off, ROM_HEADER)) {
            out->truncated = true;
            return;
        }
        uint32_t sig = nv_rd16(rom + off);
        if (sig != 0xAA55 && sig != 0x4E56) {
            out->problem = "нет подписи образа";
            return;
        }
        uint32_t pcir = nv_rd16(rom + off + 0x18);
        if (!nv_fits(len, off + pcir, PCIR_SIZE)) {
            out->truncated = true;
            return;
        }
        const uint8_t *p = rom + off + pcir;
        if (!nv_tag(p, "PCIR") && !nv_tag(p, "NPDS")) {
            out->problem = "нет структуры PCIR";
            return;
        }
        uint32_t size = nv_rd16(p + 0x10) * NV_ROM_BLOCK;
        uint8_t type = p[0x14];
        bool last = (p[0x15] & 0x80) != 0;
        uint32_t npde = off + ((pcir + nv_rd16(p + 0x0A) + 0x0F) & ~0x0Fu);
        if (nv_fits(len, npde, NPDE_SIZE) && nv_tag(rom + npde, "NPDE") &&
            nv_rd16(rom + npde + 8)) {
            size = nv_rd16(rom + npde + 8) * NV_ROM_BLOCK;
            last = (rom[npde + 0x0A] & 0x80) != 0;
        }
        if (type == NVIDIA_IMAGE_NBSI)
            last = true;
        if (!size) {
            out->problem = "образ нулевого размера";
            return;
        }
        if (!nv_fits(len, off, size)) {
            out->truncated = true;
            return;
        }
        out->images[out->count].offset = off;
        out->images[out->count].size = size;
        out->images[out->count].type = type;
        ++out->count;
        if (last) {
            out->complete = true;
            return;
        }
        off = (off + size + NV_ROM_BLOCK - 1) & ~(NV_ROM_BLOCK - 1);
    }
    out->problem = "слишком много образов, я чет запутался";
}

static bool nv_falcon_pointer(const uint8_t *image, uint32_t size,
                              uint32_t *pointer)
{
    static const uint8_t BIT_ID[6] = {0xFF, 0xB8, 'B', 'I', 'T', 0};
    const uint32_t BIT_HEADER = 12, TOKEN_SIZE = 6;
    for (uint32_t at = 0; nv_fits(size, at, BIT_HEADER); ++at) {
        bool same = true;
        for (int i = 0; i < 6 && same; ++i)
            same = image[at + i] == BIT_ID[i];
        if (!same)
            continue;
        uint32_t header_size = image[at + 8];
        uint32_t token_size = image[at + 9];
        uint32_t tokens = image[at + 10];
        if (token_size < TOKEN_SIZE)
            return false;
        for (uint32_t i = 0; i < tokens; ++i) {
            uint32_t entry = at + header_size + i * token_size;
            if (!nv_fits(size, entry, TOKEN_SIZE))
                return false;
            if (image[entry] != NV_BIT_TOKEN_FALCON)
                continue;
            uint32_t data = nv_rd16(image + entry + 4);
            if (!nv_fits(size, data, 4))
                return false;
            *pointer = nv_rd32(image + data);
            return true;
        }
        return false;
    }
    return false;
}

static bool nv_read_descriptor(const uint8_t *d, uint32_t available,
                               struct nvidia_fwsec_info *out)
{
    const uint32_t V2_SIZE = 60, V3_SIZE = 44;
    if (available < 4)
        return false;
    out->descriptor_version = d[1];
    out->descriptor_size = nv_rd32(d) >> 16;
    if (out->descriptor_version == 3) {
        if (available < V3_SIZE)
            return false;
        out->stored_size = nv_rd32(d + 4);
        out->pkc_data_offset = nv_rd32(d + 8);
        out->interface_offset = nv_rd32(d + 12);
        out->imem_phys_base = nv_rd32(d + 16);
        out->imem_size = nv_rd32(d + 20);
        out->dmem_phys_base = nv_rd32(d + 28);
        out->dmem_size = nv_rd32(d + 32);
        out->engine_mask = (uint16_t)nv_rd16(d + 36);
        out->ucode_id = d[38];
        out->signature_count = d[39];
        out->signature_versions = (uint16_t)nv_rd16(d + 40);
    } else if (out->descriptor_version == 2) {
        if (available < V2_SIZE)
            return false;
        out->stored_size = nv_rd32(d + 4);
        out->imem_size = nv_rd32(d + 24);
        out->dmem_size = nv_rd32(d + 48);
    } else {
        return false;
    }
    return true;
}

struct nvidia_fwsec_info nvidia_find_fwsec(
    const uint8_t *rom, uint32_t len, const struct nvidia_rom_layout *layout)
{
    struct nvidia_fwsec_info out;
    memset(&out, 0, sizeof(out));
    const struct nvidia_rom_image *at = NULL;
    const struct nvidia_rom_image *sec = NULL;
    for (int i = 0; i < layout->count; ++i) {
        const struct nvidia_rom_image *im = &layout->images[i];
        if (im->type == NVIDIA_IMAGE_PC_AT && !at)
            at = im;
        if (im->type == NVIDIA_IMAGE_FWSEC && !sec)
            sec = im;
    }
    if (!at) {
        out.problem = "нет образа PC-AT";
        return out;
    }
    if (!sec) {
        out.problem = "нет образа FWSEC";
        return out;
    }
    out.section_offset = sec->offset;
    uint32_t pointer = 0;
    if (!nv_falcon_pointer(rom + at->offset, at->size, &pointer)) {
        out.problem = "нет раздела Falcon в BIT";
        return out;
    }
    if (pointer < at->size) {
        out.problem = "ссылка на таблицу Falcon мимо FWSEC";
        return out;
    }
    out.lookup_offset = sec->offset + (pointer - at->size);
    if (!nv_fits(len, out.lookup_offset, 4)) {
        out.problem = "таблица Falcon за концом ROM";
        return out;
    }
    const uint8_t *table = rom + out.lookup_offset;
    uint32_t header_len = table[1], entry_len = table[2], entries = table[3];
    if (entry_len < 6 ||
        !nv_fits(len, out.lookup_offset, header_len + entries * entry_len)) {
        out.problem = "таблица Falcon повреждена, скорее в excel восстанавливай!";
        return out;
    }
    for (uint32_t i = 0; i < entries; ++i) {
        const uint8_t *e = table + header_len + i * entry_len;
        if (e[0] != NV_APP_FWSEC_PROD)
            continue;
        uint32_t data = nv_rd32(e + 2);
        if (data < at->size) {
            out.problem = "ссылка на FWSEC мимо образа";
            return out;
        }
        out.ucode_offset = sec->offset + (data - at->size);
        if (!nv_fits(len, out.ucode_offset, 4) ||
            !nv_read_descriptor(rom + out.ucode_offset,
                                len - out.ucode_offset, &out)) {
            out.problem = "неизвестный дескриптор FWSEC";
            return out;
        }
        if (!nv_fits(len, out.ucode_offset,
                     out.descriptor_size + out.imem_size + out.dmem_size)) {
            out.problem = "код FWSEC за концом ROM";
            return out;
        }
        out.found = true;
        return out;
    }
    out.problem = "в таблице нет боевого FWSEC";
    return out;
}

uint32_t nvidia_fuse_version_of(uint32_t fuse)
{
    uint32_t version = 0;
    for (fuse &= 0xFFFF; fuse; fuse >>= 1)
        ++version;
    return version;
}

static bool nv_select_signature(const struct nvidia_fwsec_info *f,
                                uint32_t fuse_version,
                                struct nvidia_fwsec_plan *plan)
{
    const uint32_t SIGNATURE_SIZE = 384, DESCRIPTOR_V3 = 44;
    if (f->descriptor_version != 3) {
        plan->problem = "нужен дескриптор v3";
        return false;
    }
    if (fuse_version > 15 || !(f->signature_versions & (1u << fuse_version))) {
        plan->problem = "нет подписи под версию предохранителя";
        return false;
    }
    uint32_t below = f->signature_versions & ((1u << fuse_version) - 1);
    while (below) {
        plan->signature_index += below & 1;
        below >>= 1;
    }
    if (plan->signature_index >= f->signature_count) {
        plan->problem = "подписей меньше, чем версий";
        return false;
    }
    plan->signature_rom_offset =
        f->ucode_offset + DESCRIPTOR_V3 + plan->signature_index * SIGNATURE_SIZE;
    plan->signature_patch = f->imem_size + f->pkc_data_offset;
    if (plan->signature_patch + SIGNATURE_SIZE > f->imem_size + f->dmem_size) {
        plan->problem = "подпись не влезает в код";
        return false;
    }
    return true;
}

static bool nv_find_mapper(const uint8_t *code, const struct nvidia_fwsec_info *f,
                           struct nvidia_fwsec_plan *plan)
{
    const uint32_t APPIF_DMEMMAPPER = 4, MAPPER_SIZE = 64,
                   FRTS_COMMAND_SIZE = 44;
    uint32_t total = f->imem_size + f->dmem_size;
    uint32_t table = f->imem_size + f->interface_offset;
    if (!nv_fits(total, table, 4) || code[table] != 1) {
        plan->problem = "нет таблицы интерфейсов";
        return false;
    }
    uint32_t header_size = code[table + 1], entry_size = code[table + 2],
             entries = code[table + 3];
    for (uint32_t i = 0; i < entries; ++i) {
        uint32_t e = table + header_size + i * entry_size;
        if (!nv_fits(total, e, 8))
            break;
        if (nv_rd32(code + e) != APPIF_DMEMMAPPER)
            continue;
        uint32_t mapper = f->imem_size + nv_rd32(code + e + 4);
        if (!nv_fits(total, mapper, MAPPER_SIZE) || !nv_tag(code + mapper, "DMAP")) {
            plan->problem = "нет DMAP";
            return false;
        }
        plan->mapper_offset = mapper;
        plan->command_offset = f->imem_size + nv_rd32(code + mapper + 8);
        plan->command_size = nv_rd32(code + mapper + 12);
        if (plan->command_size < FRTS_COMMAND_SIZE ||
            !nv_fits(total, plan->command_offset, FRTS_COMMAND_SIZE)) {
            plan->problem = "буфер команды мал";
            return false;
        }
        return true;
    }
    plan->problem = "нет записи DMEMMAPPER";
    return false;
}

struct nvidia_fwsec_plan nvidia_plan_fwsec(const uint8_t *rom, uint32_t len,
                                           const struct nvidia_fwsec_info *f,
                                           uint32_t fuse, uint64_t vidmem_bytes,
                                           uint64_t vga_base)
{
    const uint64_t ONE_MB = 1ull << 20, FRTS_ALIGN = 128ull << 10;
    struct nvidia_fwsec_plan plan;
    memset(&plan, 0, sizeof(plan));
    if (!f->found) {
        plan.problem = f->problem;
        return plan;
    }
    if (vidmem_bytes <= 3 * ONE_MB) {
        plan.problem = "не прочитан размер видеопамяти";
        return plan;
    }
    plan.fuse_version = nvidia_fuse_version_of(fuse);
    if (!nv_select_signature(f, plan.fuse_version, &plan))
        return plan;
    uint32_t code = f->ucode_offset + f->descriptor_size;
    if (!nv_fits(len, code, f->imem_size + f->dmem_size)) {
        plan.problem = "код FWSEC за концом ROM";
        return plan;
    }
    if (!nv_find_mapper(rom + code, f, &plan))
        return plan;
    const uint32_t SIGNATURE_SIZE = 384, MAPPER_SIZE = 64, COMMAND_SIZE = 44;
    bool hits_signature =
        (plan.mapper_offset < plan.signature_patch + SIGNATURE_SIZE &&
         plan.signature_patch < plan.mapper_offset + MAPPER_SIZE) ||
        (plan.command_offset < plan.signature_patch + SIGNATURE_SIZE &&
         plan.signature_patch < plan.command_offset + COMMAND_SIZE);
    if (hits_signature) {
        plan.problem = "подпись наезжает на команду";
        return plan;
    }
    plan.vga_base = vga_base;
    plan.frts_size = ONE_MB;
    plan.frts_addr = (plan.vga_base & ~(FRTS_ALIGN - 1)) - plan.frts_size;
    plan.ok = true;
    return plan;
}

static void nv_put32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        p[i] = (uint8_t)(v >> (i * 8));
}

void nvidia_build_fwsec_image(const uint8_t *rom,
                              const struct nvidia_fwsec_info *f,
                              const struct nvidia_fwsec_plan *p, uint8_t *out)
{
    const uint32_t SIGNATURE_SIZE = 384, INIT_CMD = 44, CMD_FRTS = 0x15;
    const uint32_t READ_VBIOS_SIZE = 24, READ_VBIOS_FLAGS = 2, REGION_SIZE = 20,
                   REGION_FB = 2, PAGE_SHIFT = 12;
    const uint8_t *code = rom + f->ucode_offset + f->descriptor_size;
    uint32_t total = f->imem_size + f->dmem_size;
    for (uint32_t i = 0; i < total; ++i)
        out[i] = code[i];
    const uint8_t *sig = rom + p->signature_rom_offset;
    for (uint32_t i = 0; i < SIGNATURE_SIZE; ++i)
        out[p->signature_patch + i] = sig[i];
    nv_put32(out + p->mapper_offset + INIT_CMD, CMD_FRTS);
    uint8_t *cmd = out + p->command_offset;
    for (uint32_t i = 0; i < READ_VBIOS_SIZE + REGION_SIZE; ++i)
        cmd[i] = 0;
    nv_put32(cmd, 1);
    nv_put32(cmd + 4, READ_VBIOS_SIZE);
    nv_put32(cmd + 20, READ_VBIOS_FLAGS);
    uint8_t *region = cmd + READ_VBIOS_SIZE;
    nv_put32(region, 1);
    nv_put32(region + 4, REGION_SIZE);
    nv_put32(region + 8, (uint32_t)(p->frts_addr >> PAGE_SHIFT));
    nv_put32(region + 12, (uint32_t)(p->frts_size >> PAGE_SHIFT));
    nv_put32(region + 16, REGION_FB);
}

const char *nvidia_image_type_name(uint8_t type)
{
    switch (type) {
    case NVIDIA_IMAGE_PC_AT: return "PC-AT";
    case NVIDIA_IMAGE_EFI:   return "EFI";
    case NVIDIA_IMAGE_NBSI:  return "NBSI";
    case NVIDIA_IMAGE_FWSEC: return "FWSEC";
    default:                 return "другой";
    }
}
