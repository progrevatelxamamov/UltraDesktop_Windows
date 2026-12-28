#ifndef ELF_H
#define ELF_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <process/process.h>

#define ELF_MAGIC         0x464C457F
#define ELFCLASS64        2
#define ELFDATA2LSB       1
#define EV_CURRENT        1
#define ET_NONE           0
#define ET_REL            1
#define ET_EXEC           2
#define ET_DYN            3
#define ET_CORE           4
#define EM_X86_64         62

#define PT_NULL           0
#define PT_LOAD           1
#define PT_DYNAMIC        2
#define PT_INTERP         3
#define PT_NOTE           4
#define PT_SHLIB          5
#define PT_PHDR           6
#define PT_TLS            7
#define PT_GNU_EH_FRAME   0x6474E550
#define PT_GNU_STACK      0x6474E551
#define PT_GNU_RELRO      0x6474E552

#define PF_X              0x1
#define PF_W              0x2
#define PF_R              0x4

#define DT_NULL           0
#define DT_NEEDED         1
#define DT_PLTRELSZ       2
#define DT_HASH           4
#define DT_STRTAB         5
#define DT_SYMTAB         6
#define DT_RELA           7
#define DT_RELASZ         8
#define DT_RELAENT        9
#define DT_STRSZ          10
#define DT_SYMENT         11
#define DT_INIT           12
#define DT_FINI           13
#define DT_SONAME         14
#define DT_RPATH          15
#define DT_SYMBOLIC       16
#define DT_REL            17
#define DT_RELSZ          18
#define DT_RELENT         19
#define DT_PLTREL         20
#define DT_JMPREL         23
#define DT_PLTGOT         3
#define DT_BIND_NOW       24
#define DT_INIT_ARRAY     25
#define DT_FINI_ARRAY     26
#define DT_INIT_ARRAYSZ   27
#define DT_FINI_ARRAYSZ   28
#define DT_RUNPATH        29
#define DT_FLAGS          30
#define DT_PREINIT_ARRAY  32
#define DT_PREINIT_ARRAYSZ 33
#define DT_GNU_HASH       0x6FFFFEF5
#define DT_RELR           35
#define DT_RELRGZ         36
#define DT_RELRSZ         37

#define STB_LOCAL         0
#define STB_GLOBAL        1
#define STB_WEAK          2
#define STB_GNU_UNIQUE    10
#define STT_NOTYPE        0
#define STT_OBJECT        1
#define STT_FUNC          2
#define STT_SECTION       3
#define STT_FILE          4
#define STT_COMMON        5
#define STT_TLS           6
#define STV_DEFAULT       0
#define SHN_UNDEF         0

#define R_X86_64_NONE           0
#define R_X86_64_64             1
#define R_X86_64_PC32           2
#define R_X86_64_GOT32          3
#define R_X86_64_PLT32          4
#define R_X86_64_COPY           5
#define R_X86_64_GLOB_DAT       6
#define R_X86_64_JUMP_SLOT      7
#define R_X86_64_RELATIVE       8
#define R_X86_64_GOTPCREL       9
#define R_X86_64_32             10
#define R_X86_64_32S            11
#define R_X86_64_16             12
#define R_X86_64_PC16           13
#define R_X86_64_8              14
#define R_X86_64_PC8            15
#define R_X86_64_DTPMOD64       16
#define R_X86_64_DTPOFF64       17
#define R_X86_64_TPOFF64        18
#define R_X86_64_TLSGD          19
#define R_X86_64_TLSLD          20
#define R_X86_64_DTPOFF32       21
#define R_X86_64_WORD32         22
#define R_X86_64_GOTOFF64       25
#define R_X86_64_GOTPCREL64     28
#define R_X86_64_PLTOFF64       31
#define R_X86_64_GOTPC32        3
#define R_X86_64_GOT64          5
#define R_X86_64_IRELATIVE      37
#define R_X86_64_RELATIVE64     38
#define R_X86_64_GOTPCRELX      41
#define R_X86_64_REX_GOTPCRELX  42

#define AT_NULL         0
#define AT_IGNORE       1
#define AT_EXECFD       2
#define AT_PHDR         3
#define AT_PHENT        4
#define AT_PHNUM        5
#define AT_PAGESZ       6
#define AT_BASE         7
#define AT_FLAGS        8
#define AT_ENTRY        9
#define AT_NOTELF       10
#define AT_UID          11
#define AT_EUID         12
#define AT_GID          13
#define AT_EGID         14
#define AT_CLKTCK       17
#define AT_SECURE       23
#define AT_RANDOM       25
#define AT_HWCAP        16
#define AT_EXECFN       31
#define AT_SYSINFO      32
#define AT_SYSINFO_EHDR 33

struct elf64_ehdr {
    uint32_t e_magic;
    uint8_t e_class;
    uint8_t e_data;
    uint8_t e_version;
    uint8_t e_osabi;
    uint8_t e_abiversion;
    uint8_t e_pad[7];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version2;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} __attribute__((packed));

struct elf64_phdr {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} __attribute__((packed));

struct elf64_shdr {
    uint32_t sh_name;
    uint32_t sh_type;
    uint64_t sh_flags;
    uint64_t sh_addr;
    uint64_t sh_offset;
    uint64_t sh_size;
    uint32_t sh_link;
    uint32_t sh_info;
    uint64_t sh_addralign;
    uint64_t sh_entsize;
} __attribute__((packed));

struct elf64_sym {
    uint32_t st_name;
    uint8_t st_info;
    uint8_t st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} __attribute__((packed));

struct elf64_dyn {
    int64_t d_tag;
    union {
        uint64_t d_val;
        uint64_t d_ptr;
    } d_un;
} __attribute__((packed));

struct elf64_rela {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t r_addend;
} __attribute__((packed));

struct elf64_rel {
    uint64_t r_offset;
    uint64_t r_info;
} __attribute__((packed));

static inline uint32_t elf64_r_sym(uint64_t info) { return (uint32_t)(info >> 32); }
static inline uint32_t elf64_r_type(uint64_t info) { return (uint32_t)(info & 0xffffffffULL); }
static inline uint8_t elf64_st_bind(uint8_t info) { return (uint8_t)(info >> 4); }
static inline uint8_t elf64_st_type(uint8_t info) { return (uint8_t)(info & 0xf); }

struct elf_loaded_info {
    uint64_t base;
    uint64_t entry;
    uint64_t phdr;
    uint64_t phnum;
    uint64_t minva;
    uint64_t maxva;
};

int elf_exec(struct process *p, const char *path, char *const argv[],
             char *const envp[]);

int elf_load_image(struct process *p, const char *path, char *const argv[],
                   char *const envp[], uint64_t *entry_out, uint64_t *rsp_out,
                   uint64_t *fs_base_out);

#endif
