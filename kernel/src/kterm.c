#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdarg.h>
#include <stb.h>
#include <limine.h>
#include <services/inoutservice.h>
#include <services/globaltimeservice.h>
#include <scheduler/scheduler.h>
#include <net/ping.h>
#include <fs/vfs.h>
#include <services/partservice.h>
#include <process/process.h>
#include <elf/elf.h>
#include <drv/nvidia.h>
#include <mm/malloc.h>
#include <gfx/wm.h>
#include <string.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include <uacpi/namespace.h>
#include <uacpi/sleep.h>
#include <uacpi/types.h>

extern uint64_t get_avalible_display_count(void);
extern struct limine_framebuffer_request dump_of_framebuffer_request;

/* ========================================================================= */
/*                         ВСТРОЕННЫЙ ДВИЖОК КУРСОРА                         */
/* ========================================================================= */

#define CURSOR_W 12
#define CURSOR_H 19

static const char s_cursor_sprite[CURSOR_H][CURSOR_W + 1] = {
    "B...........", "BB..........", "BWB.........", "BWWWB.......",
    "BWWWWWB.....", "BWWWWWWWB...", "BWWWWWWWWWB.", "BWWWWWWWWWWB",
    "BWWWWWWBBBBB", "BWWWWWB.....", "BWWWWB......", "BWWBWWB.....",
    "BWB.BWWB....", "BB..BWWB....", "B....BWWB...", ".....BWWB...",
    "......BB....", "............", "............"
};

static uint32_t *s_fb = NULL;
static uint32_t  s_fb_width = 0;
static uint32_t  s_fb_height = 0;
static uint32_t  s_fb_stride = 0;

static uint32_t s_bg_buffer[CURSOR_W * CURSOR_H];
static int32_t  s_prev_x = -1;
static int32_t  s_prev_y = -1;
static int32_t  s_prev_w = 0;
static int32_t  s_prev_h = 0;
static bool     s_has_prev = false;

static void cursor_init(uint32_t *fb_base, uint32_t width, uint32_t height, uint32_t pitch_bytes) {
    s_fb = fb_base;
    s_fb_width = width;
    s_fb_height = height;
    s_fb_stride = pitch_bytes / 4;
    s_has_prev = false;
}

static void cursor_erase(void) {
    if (!s_has_prev || !s_fb) return;
    for (int32_t row = 0; row < s_prev_h; row++) {
        for (int32_t col = 0; col < s_prev_w; col++) {
            uint32_t fb_idx = (s_prev_y + row) * s_fb_stride + (s_prev_x + col);
            s_fb[fb_idx] = s_bg_buffer[row * CURSOR_W + col];
        }
    }
    s_has_prev = false;
}

static void cursor_update(int32_t new_x, int32_t new_y, bool clicked) {
    if (!s_fb) return;

    cursor_erase();

    if (new_x < 0) new_x = 0;
    if (new_y < 0) new_y = 0;
    if (new_x >= (int32_t)s_fb_width)  new_x = s_fb_width - 1;
    if (new_y >= (int32_t)s_fb_height) new_y = s_fb_height - 1;

    int32_t render_w = CURSOR_W;
    int32_t render_h = CURSOR_H;
    if (new_x + render_w > (int32_t)s_fb_width)  render_w = s_fb_width - new_x;
    if (new_y + render_h > (int32_t)s_fb_height) render_h = s_fb_height - new_y;

    for (int32_t row = 0; row < render_h; row++) {
        for (int32_t col = 0; col < render_w; col++) {
            uint32_t fb_idx = (new_y + row) * s_fb_stride + (new_x + col);
            s_bg_buffer[row * CURSOR_W + col] = s_fb[fb_idx];
        }
    }

    uint32_t fill_color   = clicked ? 0x00FF3333 : 0x00FFFFFF;
    uint32_t border_color = 0x00000000;

    for (int32_t row = 0; row < render_h; row++) {
        for (int32_t col = 0; col < render_w; col++) {
            char pixel = s_cursor_sprite[row][col];
            uint32_t fb_idx = (new_y + row) * s_fb_stride + (new_x + col);

            if (pixel == 'B') s_fb[fb_idx] = border_color;
            else if (pixel == 'W') s_fb[fb_idx] = fill_color;
        }
    }

    s_prev_x = new_x;
    s_prev_y = new_y;
    s_prev_w = render_w;
    s_prev_h = render_h;
    s_has_prev = true;
}

/* ========================================================================= */
/*                          ВЫВОД ТЕКСТА И ТЕРМИНАЛ                          */
/* ========================================================================= */

void all_displays_kprint(const char *fmt, ...) {
    char buf[512];
    va_list args;
    va_start(args, fmt);
    stbsp_vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    uint64_t adc = get_avalible_display_count();
    for (uint64_t i = 0; i < adc; i++) {
        kprintf((int)i, "%s", buf);
    }
}

void print_shell_welcome(void) {
    all_displays_kprint("Kterm> ");
}

/* Буфер ввода командной строки */
#define CMD_BUFFER_SIZE 256
static char s_cmd_buf[CMD_BUFFER_SIZE];
static uint32_t s_cmd_len = 0;

static inline bool str_starts_with(const char *str, const char *prefix) {
    while (*prefix) {
        if (*str++ != *prefix++) return false;
    }
    return true;
}

static int ls_filldir(void *ctx, const char *name, unsigned int name_len,
                        vfs_ino_t ino, uint32_t type, uint64_t pos)
{
    (void)ctx;
    (void)ino;
    (void)pos;
    all_displays_kprint("  %.*s%s\n\r", (int)name_len, name,
                      type == DT_DIR ? "/" : "");
    return 0;
}

static void cmd_ls(const char *path)
{
    if (!path || !*path)
        path = ".";
    int fd = vfs_open(path, O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0) {
        all_displays_kprint("ls: cannot open %s (%d)\n\r", path, fd);
        return;
    }
    int err = vfs_iterate(fd, NULL, ls_filldir);
    if (err)
        all_displays_kprint("ls: %s (%d)\n\r", path, err);
    vfs_close(fd);
}

static void cmd_cat(const char *path)
{
    int fd = vfs_open(path, O_RDONLY, 0);
    if (fd < 0) {
        all_displays_kprint("cat: cannot open %s (%d)\n\r", path, fd);
        return;
    }
    char buf[256];
    ssize_t n;
    while ((n = vfs_read(fd, buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\n')
                all_displays_kprint("\n\r");
            else if (c == '\r')
                continue;
            else if ((c >= 32 && c <= 126) || c == '\t')
                all_displays_kprint("%c", c);
            else
                all_displays_kprint(".");
        }
    }
    if (n < 0)
        all_displays_kprint("cat: read error %s (%d)\n\r", path, (int)n);
    else
        all_displays_kprint("\n\r");
    vfs_close(fd);
}

static void mount_print_cb(const char *source, const char *target,
                           const char *fstype, uint32_t flags, void *ctx)
{
    (void)ctx;
    all_displays_kprint("%s on %s type %s (%s)\n\r", source, target, fstype,
                      (flags & VFS_RDONLY) ? "ro" : "rw");
}

/* Диспетчер команд */
/* ========================================================================= */
/*                         ПИТАНИЕ И БАТАРЕЯ (uACPI)                          */
/* ========================================================================= */

#define PWR_UNKNOWN 0xFFFFFFFFull

/* Целое из пакета _BST/_BIF; ok=false, если элемента нет или он не число. */
static uint64_t pwr_elem(const uacpi_object_array *a, size_t i, bool *ok)
{
    uint64_t v = 0;
    *ok = i < a->count && uacpi_object_get_integer(a->objects[i], &v) == UACPI_STATUS_OK;
    return *ok ? v : 0;
}

/* Вычисляет пакет (_BIF/_BST) по пути относительно узла; вернуть NULL при ошибке. */
static uacpi_object *pwr_eval_pkg(uacpi_namespace_node *n, const char *path,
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

static uacpi_iteration_decision pwr_ac_cb(void *user, uacpi_namespace_node *node,
                                          uint32_t depth)
{
    (void)depth;
    int *count = user;
    uint64_t online = 0;
    (*count)++;
    if (uacpi_eval_integer(node, "_PSR", NULL, &online) == UACPI_STATUS_OK)
        all_displays_kprint("Адаптер питания: %s\n\r", online ? "подключён" : "отключён");
    else
        all_displays_kprint("Адаптер питания: состояние неизвестно\n\r");
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static uacpi_iteration_decision pwr_bat_cb(void *user, uacpi_namespace_node *node,
                                           uint32_t depth)
{
    (void)depth;
    int *idx = user;
    (*idx)++;
    all_displays_kprint("Батарея %d:\n\r", *idx);

    uacpi_object_array bif, bst;
    uacpi_object *bif_obj = pwr_eval_pkg(node, "_BIF", &bif);
    uacpi_object *bst_obj = pwr_eval_pkg(node, "_BST", &bst);
    if (!bif_obj || !bst_obj) {
        all_displays_kprint("  данные батареи недоступны (_BIF/_BST)\n\r");
    } else {
        bool ok;
        uint64_t unit = pwr_elem(&bif, 0, &ok);
        const char *cap_unit = (ok && unit == 1) ? "мАч" : "мВт·ч";
        uint64_t design = pwr_elem(&bif, 1, &ok);
        uint64_t full = pwr_elem(&bif, 2, &ok);
        uint64_t state = pwr_elem(&bst, 0, &ok);
        uint64_t rate = pwr_elem(&bst, 1, &ok);
        uint64_t remain = pwr_elem(&bst, 2, &ok);
        uint64_t volt = pwr_elem(&bst, 3, &ok);

        const char *st;
        if (state & 0x4)
            st = "критический уровень";
        else if (state & 0x2)
            st = "заряжается";
        else if (state & 0x1)
            st = "разряжается";
        else
            st = "полностью заряжена / от сети";
        all_displays_kprint("  состояние: %s\n\r", st);

        if (remain != PWR_UNKNOWN && full != 0 && full != PWR_UNKNOWN)
            all_displays_kprint("  заряд: %llu%%\n\r", (unsigned long long)(remain * 100 / full));
        if (remain != PWR_UNKNOWN)
            all_displays_kprint("  остаток: %llu %s\n\r", (unsigned long long)remain, cap_unit);
        if (full != PWR_UNKNOWN)
            all_displays_kprint("  полная ёмкость: %llu %s\n\r", (unsigned long long)full, cap_unit);
        if (design != PWR_UNKNOWN)
            all_displays_kprint("  проектная ёмкость: %llu %s\n\r", (unsigned long long)design, cap_unit);
        if (rate != PWR_UNKNOWN)
            all_displays_kprint("  скорость разряда/заряда: %llu\n\r", (unsigned long long)rate);
        if (volt != PWR_UNKNOWN)
            all_displays_kprint("  напряжение: %llu мВ\n\r", (unsigned long long)volt);
    }
    if (bst_obj)
        uacpi_object_unref(bst_obj);
    if (bif_obj)
        uacpi_object_unref(bif_obj);
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static void cmd_battery(void)
{
    static const char *const bat_hids[] = { "PNP0C0A", NULL };
    int idx = 0;
    uacpi_status st = uacpi_find_devices_at(uacpi_namespace_root(), bat_hids,
                                            pwr_bat_cb, &idx);
    if (st != UACPI_STATUS_OK)
        all_displays_kprint("battery: %s\n\r", uacpi_status_to_string(st));
    if (idx == 0)
        all_displays_kprint("Батарей не найдено\n\r");
}

static void cmd_power_status(void)
{
    static const char *const ac_hids[] = { "ACPI0003", NULL };
    int ac = 0;
    uacpi_find_devices_at(uacpi_namespace_root(), ac_hids, pwr_ac_cb, &ac);
    if (ac == 0)
        all_displays_kprint("Адаптер питания не найден\n\r");
    cmd_battery();
}

static void cmd_poweroff(void)
{
    all_displays_kprint("Выключение...\n\r");
    uacpi_status st = uacpi_prepare_for_sleep_state(UACPI_SLEEP_STATE_S5);
    if (st != UACPI_STATUS_OK) {
        all_displays_kprint("poweroff: подготовка S5: %s\n\r", uacpi_status_to_string(st));
        return;
    }
    __asm__ volatile("cli");
    st = uacpi_enter_sleep_state(UACPI_SLEEP_STATE_S5);
    /* При успехе сюда не возвращаемся. */
    all_displays_kprint("poweroff: %s\n\r", uacpi_status_to_string(st));
    for (;;)
        __asm__ volatile("hlt");
}

static void cmd_reboot(void)
{
    all_displays_kprint("Перезагрузка...\n\r");
    uacpi_status st = uacpi_reboot();
    if (st != UACPI_STATUS_OK)
        all_displays_kprint("reboot: %s\n\r", uacpi_status_to_string(st));
}

static void cmd_parts(const char *arg)
{
    disk_t *only = NULL;
    if (arg && *arg) {
        only = disk_get_by_name(arg);
        if (!only) {
            all_displays_kprint("parts: unknown disk %s\n\r", arg);
            return;
        }
    }
    for (uint32_t i = 1; i <= disk_get_count(); i++) {
        disk_t *disk = disk_get_by_id(i);
        if (!disk)
            continue;
        if (only && disk != only)
            continue;
        struct part_table_info info;
        int r = part_read_table(disk, &info);
        if (r) {
            all_displays_kprint("%s: %d\n\r", disk->name, r);
            continue;
        }
        all_displays_kprint("%s: scheme=%s partitions=%d\n\r", disk->name,
                          part_scheme_name(info.scheme), info.partition_count);
        struct part_entry arr[16];
        int n = part_list(disk, arr, 16);
        for (int k = 0; k < n; k++) {
            if (arr[k].is_logical)
                all_displays_kprint("  %s (logical) [%llu..%llu] %llu sectors (%llu MiB) %s\n\r",
                                  arr[k].name, (unsigned long long)arr[k].first_lba,
                                  (unsigned long long)arr[k].last_lba,
                                  (unsigned long long)arr[k].sectors,
                                  (unsigned long long)(arr[k].size_bytes / 1048576),
                                  part_mbr_type_name(arr[k].mbr_type));
            else if (info.scheme == PART_SCHEME_GPT) {
                char guid[40];
                char uguid[40];
                part_guid_format(arr[k].type_guid, guid, sizeof(guid));
                part_guid_format(arr[k].unique_guid, uguid, sizeof(uguid));
                all_displays_kprint("  %s [%llu..%llu] %llu sectors (%llu MiB) %s [%s] %s\n\r",
                                  arr[k].name, (unsigned long long)arr[k].first_lba,
                                  (unsigned long long)arr[k].last_lba,
                                  (unsigned long long)arr[k].sectors,
                                  (unsigned long long)(arr[k].size_bytes / 1048576),
                                  guid, arr[k].label, uguid);
            } else {
                all_displays_kprint("  %s%s [%llu..%llu] %llu sectors (%llu MiB) %s\n\r",
                                  arr[k].name, arr[k].bootable ? " *" : "",
                                  (unsigned long long)arr[k].first_lba,
                                  (unsigned long long)arr[k].last_lba,
                                  (unsigned long long)arr[k].sectors,
                                  (unsigned long long)(arr[k].size_bytes / 1048576),
                                  part_mbr_type_name(arr[k].mbr_type));
            }
        }
    }
}


static void ps_cb(struct process *pr, void *ctx)
{
    (void)ctx;
    all_displays_kprint("pid=%llu ppid=%llu uid=%u threads=%d exit=%d %s\n\r",
                        (unsigned long long)pr->pid,
                        (unsigned long long)pr->ppid,
                        pr->cred.euid, pr->thread_count,
                        pr->exited ? pr->exit_code : -99,
                        pr->exepath[0] ? pr->exepath : "(kernel)");
}

static void cmd_ps(void)
{
    all_displays_kprint("PID PPID UID THREADS STATE NAME\n\r");
    process_list_foreach(ps_cb, NULL);
    all_displays_kprint("threads total: %u\n\r",
                        (unsigned int)sched_get_thread_count());
}

static void cmd_exec(const char *arg)
{
    if (!arg || !*arg) {
        all_displays_kprint("Usage: exec <path> [args...]\n\r");
        return;
    }
    char pathbuf[512];
    strncpy(pathbuf, arg, sizeof(pathbuf) - 1);
    pathbuf[sizeof(pathbuf) - 1] = 0;
    char *argv[32];
    char storage[512];
    int argc = 0;
    char *p = storage;
    char *src = pathbuf;
    while (*src && argc < 32) {
        while (*src == ' ')
            src++;
        if (!*src)
            break;
        char *start = src;
        while (*src && *src != ' ')
            src++;
        size_t len = (size_t)(src - start);
        if (p + len + 1 >= storage + sizeof(storage))
            break;
        memcpy(p, start, len);
        p[len] = 0;
        argv[argc++] = p;
        p += len + 1;
    }
    argv[argc] = NULL;
    if (argc == 0) {
        all_displays_kprint("exec: empty command\n\r");
        return;
    }
    struct process *pr = process_create(NULL);
    if (!pr) {
        all_displays_kprint("exec: no memory for process\n\r");
        return;
    }
    process_setup_stdio(pr);
    char *envp[] = { NULL };
    const char *path = argv[0];
    if (path[0] != '/') {
        char cwd[256];
        if (vfs_getcwd(cwd, sizeof(cwd)) == 0)
            strcpy(pr->cwd, cwd);
    }
    int r = elf_exec(pr, path, argv, envp);
    if (r != 0) {
        all_displays_kprint("exec: %s failed (%d)\n\r", path, r);
        process_exit(pr, 127);
        return;
    }
    all_displays_kprint("exec: started pid=%llu %s\n\r",
                        (unsigned long long)pr->pid, path);
}

/* ========================================================================= */
/*                 NVIDIA: состояние, GSP, мониторы, копировщик              */
/* ========================================================================= */

static void gpu_log_line(const char *line)
{
    if (line)
        all_displays_kprint("gpu: %s\n\r", line);
}

static void gpu_card_line(struct nvidia_card *card)
{
    const char *name = nvidia_chip_name(card->chip.chipset);
    device_t *d = card->dev;
    all_displays_kprint("  %s%s (0x%03x rev %u) %02x:%02x.%x BAR0 0x%llx "
                        "память %s%s\n\r",
                        name ? name : "неизвестный чип", "", card->chip.chipset,
                        card->chip.revision, d ? d->bus_num : 0,
                        d ? d->slot : 0, d ? d->func : 0,
                        (unsigned long long)card->bar0,
                        card->memory_decode ? "вкл" : "выкл",
                        nvidia_gsp_booted() ? ", GSP запущен" : "");
}

static void gpu_falcon_line(const char *name, const struct nvidia_falcon_regs *r)
{
    struct nvidia_falcon_state f =
        nvidia_decode_falcon(r->cpuctl, r->riscv_cpuctl);
    all_displays_kprint("  %s: CPUCTL %08x, RISC-V %08x, MBOX %08x %08x, OS %08x\n\r",
                        name, r->cpuctl, r->riscv_cpuctl, r->mailbox0,
                        r->mailbox1, r->os);
    all_displays_kprint("    Falcon %s, RISC-V %s%s\n\r",
                        !f.falcon_readable ? "не отвечает"
                        : f.halted          ? "остановлен"
                                            : "не остановлен",
                        !f.riscv_readable ? "не отвечает"
                        : f.riscv_active  ? "включён"
                                          : "выключен",
                        f.riscv_halted ? ", стоит" : "");
}

static void gpu_state(struct nvidia_card *card)
{
    struct nvidia_state_regs r = nvidia_read_state_regs(card);
    struct nvidia_card_state s = nvidia_decode_state(&r);
    if (!s.gfw_readable)
        all_displays_kprint("  загрузка карты (GFW): регистр закрыт, маска %08x\n\r",
                            r.gfw_mask);
    else
        all_displays_kprint("  загрузка карты (GFW): %s, шаг %02x\n\r",
                            s.gfw_done ? "завершена" : "идёт", s.gfw_progress);
    all_displays_kprint("  этап 3 загрузки: %08x\n\r", r.boot_stage_3);
    all_displays_kprint("  видеопамять: %u МиБ, доступно %u МиБ%s\n\r",
                        s.vidmem_mb, s.usable_mb, s.ecc ? ", ECC" : "");
    all_displays_kprint("  %sдисплейный блок, предохранитель %08x\n\r",
                        s.display_present ? "" : "нет, ", r.display_fuse);
    if (s.vga_workspace_valid)
        all_displays_kprint("  рабочая область VGA: 0x%llx\n\r",
                            (unsigned long long)s.vga_workspace);
    else
        all_displays_kprint("  рабочая область VGA: нет, регистр %08x\n\r",
                            r.vga_workspace);
    if (s.wpr2_set)
        all_displays_kprint("  WPR2: 0x%llx - 0x%llx\n\r",
                            (unsigned long long)s.wpr2_lo,
                            (unsigned long long)s.wpr2_hi);
    else
        all_displays_kprint("  WPR2: не настроена, %08x %08x\n\r", r.wpr2_lo,
                            r.wpr2_hi);
    gpu_falcon_line("GSP", &r.gsp);
    gpu_falcon_line("SEC2", &r.sec2);
}

static void gpu_fwsec_plan_print(struct nvidia_card *card,
                                 const uint8_t *rom, uint32_t len,
                                 const struct nvidia_rom_layout *layout)
{
    struct nvidia_fwsec_info f = nvidia_find_fwsec(rom, len, layout);
    if (!f.found) {
        all_displays_kprint("  FWSEC: %s\n\r",
                            f.problem ? f.problem : "не найден");
        return;
    }
    struct nvidia_state_regs regs = nvidia_read_state_regs(card);
    struct nvidia_card_state s = nvidia_decode_state(&regs);
    uint64_t fb_size = nvidia_usable_fb_bytes(card->chip.chipset, &s);
    uint64_t vga = nvidia_vga_workspace_base(fb_size, &s);
    struct nvidia_fwsec_plan p = nvidia_plan_fwsec(
        rom, len, &f, nvidia_read_gsp_fuse(card, f.ucode_id), fb_size, vga);
    all_displays_kprint("  FWSEC: ucode %u, образ %u+%u байт, подпись %u\n\r",
                        f.ucode_id, f.imem_size, f.dmem_size,
                        f.signature_count);
    if (!p.ok) {
        all_displays_kprint("  план FWSEC: %s\n\r",
                            p.problem ? p.problem : "не сложился");
        return;
    }
    all_displays_kprint("  план: fuse %u, подпись #%u, FRTS 0x%llx (%llu байт)\n\r",
                        p.fuse_version, p.signature_index,
                        (unsigned long long)p.frts_addr,
                        (unsigned long long)p.frts_size);
}

static void gpu_vbios(struct nvidia_card *card)
{
    const uint32_t ROM_CAP = 0x100000;
    uint8_t *rom = (uint8_t *)malloc(ROM_CAP);
    if (!rom) {
        all_displays_kprint("  не хватило памяти под VBIOS\n\r");
        return;
    }
    struct nvidia_rom_layout layout;
    uint32_t len = nvidia_read_vbios_ex(card, rom, ROM_CAP, &layout);
    all_displays_kprint("  прочитано 0x%x байт\n\r", len);
    if (layout.problem)
        all_displays_kprint("  ROM: %s\n\r", layout.problem);
    for (int i = 0; i < layout.count; ++i) {
        const struct nvidia_rom_image *im = &layout.images[i];
        all_displays_kprint("  образ %d: 0x%x, 0x%x байт, %s\n\r", i, im->offset,
                            im->size, nvidia_image_type_name(im->type));
    }
    if (len)
        gpu_fwsec_plan_print(card, rom, len, &layout);
    free(rom);
}

static void gpu_fwsec_yes(struct nvidia_card *card)
{
    const uint32_t ROM_CAP = 0x100000;
    uint8_t *rom = (uint8_t *)malloc(ROM_CAP);
    if (!rom) {
        all_displays_kprint("  не хватило памяти под VBIOS\n\r");
        return;
    }
    struct nvidia_rom_layout layout;
    uint32_t len = nvidia_read_vbios_ex(card, rom, ROM_CAP, &layout);
    struct nvidia_fwsec_info f = nvidia_find_fwsec(rom, len, &layout);
    if (!f.found) {
        all_displays_kprint("  FWSEC: %s\n\r",
                            f.problem ? f.problem : "не найден");
        free(rom);
        return;
    }
    struct nvidia_state_regs regs = nvidia_read_state_regs(card);
    struct nvidia_card_state s = nvidia_decode_state(&regs);
    uint64_t fb_size = nvidia_usable_fb_bytes(card->chip.chipset, &s);
    uint64_t vga = nvidia_vga_workspace_base(fb_size, &s);
    struct nvidia_fwsec_plan p = nvidia_plan_fwsec(
        rom, len, &f, nvidia_read_gsp_fuse(card, f.ucode_id), fb_size, vga);
    if (!p.ok) {
        all_displays_kprint("  план FWSEC: %s\n\r",
                            p.problem ? p.problem : "не сложился");
        free(rom);
        return;
    }
    uint32_t total = f.imem_size + f.dmem_size;
    uint8_t *image = (uint8_t *)malloc(total);
    if (!image) {
        all_displays_kprint("  не хватило памяти под код FWSEC\n\r");
        free(rom);
        return;
    }
    nvidia_build_fwsec_image(rom, &f, &p, image);
    free(rom);
    struct nvidia_fwsec_run r = nvidia_run_fwsec(card, &f, &p, image, gpu_log_line);
    free(image);
    if (r.ok) {
        all_displays_kprint("  FWSEC готов: MBOX0 %08x, WPR2 0x%x..0x%x\n\r",
                            r.mailbox0, r.wpr2_lo, r.wpr2_hi);
    } else {
        all_displays_kprint("  FWSEC не отработал: %s (MBOX0 %08x, ошибка FRTS %u)\n\r",
                            r.problem ? r.problem : "?", r.mailbox0,
                            r.frts_error);
    }
}

static void gpu_chip_lower(const struct nvidia_card *card, char *dst, size_t cap)
{
    const char *name = nvidia_chip_name(card->chip.chipset);
    size_t k = 0;
    if (name)
        for (; name[k] && k + 1 < cap; ++k) {
            char c = name[k];
            dst[k] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
        }
    dst[k] = 0;
}

static void gpu_range(const char *name, const struct nvidia_fb_range *r)
{
    all_displays_kprint("  %-10s 0x%llx .. 0x%llx (%llu МиБ)\n\r", name,
                        (unsigned long long)r->start,
                        (unsigned long long)r->end,
                        (unsigned long long)((r->end - r->start) >> 20));
}

static void gpu_layout(struct nvidia_card *card)
{
    char chip_low[32];
    gpu_chip_lower(card, chip_low, sizeof(chip_low));
    char path[128];
    const char *pre = "firmware/nvidia/";
    const char *mid = "/bootloader-570.144.bin";
    size_t k = 0;
    for (const char *c = pre; *c; ++c)
        path[k++] = *c;
    for (const char *c = chip_low; *c; ++c)
        path[k++] = *c;
    for (const char *c = mid; *c; ++c)
        path[k++] = *c;
    path[k] = 0;
    uint64_t bl_size = 0;
    uint8_t *bl = nvidia_fw_load(path, &bl_size);
    uint64_t gsp_size = 0;
    uint8_t *gsp_buf = nvidia_fw_load("firmware/nvidia/gsp-570.144.bin",
                                      &gsp_size);
    if (!bl || !gsp_buf) {
        all_displays_kprint("  файлы прошивки не найдены на ESP\n\r");
        if (bl)
            nvidia_fw_free(bl);
        if (gsp_buf)
            nvidia_fw_free(gsp_buf);
        return;
    }
    struct nvidia_riscv_info v = nvidia_parse_bootloader(bl, bl_size);
    struct nvidia_elf_section fw;
    bool fw_ok = nvidia_find_elf_section(gsp_buf, gsp_size, ".fwimage", &fw);
    nvidia_fw_free(gsp_buf);
    if (v.problem || !fw_ok) {
        all_displays_kprint("  файлы прошивки не разобрались\n\r");
        nvidia_fw_free(bl);
        return;
    }
    struct nvidia_state_regs regs = nvidia_read_state_regs(card);
    struct nvidia_card_state s = nvidia_decode_state(&regs);
    uint64_t fb_size = nvidia_usable_fb_bytes(card->chip.chipset, &s);
    if (fb_size < (1ull << 30)) {
        all_displays_kprint("  размер памяти не прочитан\n\r");
        nvidia_fw_free(bl);
        return;
    }
    struct nvidia_fb_layout l = nvidia_compute_fb_layout(
        fb_size, nvidia_vga_workspace_base(fb_size, &s), v.data_size, fw.size);
    all_displays_kprint("  раскладка видеопамяти для GSP, карта не трогается\n\r");
    gpu_range("VGA", &l.vga);
    gpu_range("FRTS", &l.frts);
    gpu_range("загрузчик", &l.boot);
    gpu_range("образ", &l.elf);
    gpu_range("куча WPR", &l.wpr_heap);
    gpu_range("WPR2", &l.wpr2);
    gpu_range("куча", &l.non_wpr_heap);
    struct nvidia_radix3_sizes r = nvidia_radix3_sizes(fw.size);
    all_displays_kprint("    страниц образа 0x%llx, уровень 2: 0x%llx, уровень 1: 0x%llx\n\r",
                        (unsigned long long)r.data_pages,
                        (unsigned long long)r.level2_pages,
                        (unsigned long long)r.level1_pages);
    struct nvidia_state_regs regs2 = nvidia_read_state_regs(card);
    struct nvidia_card_state now = nvidia_decode_state(&regs2);
    if (now.wpr2_set)
        all_displays_kprint("  WPR2 на карте %s с FRTS\n\r",
                            now.wpr2_lo == l.frts.start ? "совпадает" : "НЕ совпадает");
    else
        all_displays_kprint("  WPR2 на карте ещё нет\n\r");
    nvidia_fw_free(bl);
}

static void gpu_save_log_file(const char *path, const uint8_t *data, uint64_t size)
{
    if (!data || !size)
        return;
    int fd = vfs_open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return;
    uint64_t done = 0;
    while (done < size) {
        size_t chunk = size - done > 65536 ? 65536 : (size_t)(size - done);
        ssize_t n = vfs_write(fd, data + done, chunk);
        if (n <= 0)
            break;
        done += (uint64_t)n;
    }
    vfs_close(fd);
}

static void gpu_save_gsp_logs(void)
{
    struct nvidia_gsp_logs l = nvidia_gsp_logs();
    if (!l.init || !l.size)
        return;
    gpu_save_log_file("/gsp-loginit.bin", l.init, l.size);
    gpu_save_log_file("/gsp-logintr.bin", l.intr, l.size);
    gpu_save_log_file("/gsp-logrm.bin", l.rm, l.size);
    all_displays_kprint("  журналы GSP: /gsp-loginit.bin /gsp-logintr.bin /gsp-logrm.bin\n\r");
}

static void gpu_gsp(struct nvidia_card *card, bool go)
{
    if (!go) {
        if (nvidia_fw_present("firmware/nvidia/gsp-570.144.bin"))
            ;
        all_displays_kprint("  запуск: gpu gsp yes\n\r");
        return;
    }
    const char *problem = nvidia_gsp_bring_up(card, gpu_log_line);
    if (problem) {
        all_displays_kprint("  GSP не запустился: %s\n\r", problem);
        gpu_save_gsp_logs();
        return;
    }
    all_displays_kprint("  GSP запущен, смотрю 10 секунд\n\r");
    nvidia_gsp_watch(gpu_log_line);
    gpu_save_gsp_logs();
}

static void gpu_output_line(const struct nvidia_gsp_output *o)
{
    all_displays_kprint("  выход 0x%04x: %s, разъём 0x%02x%s%s%s\n\r",
                        o->display_id,
                        o->display_port ? "DisplayPort" : "HDMI/DVI",
                        o->connector, o->connected ? ", подключён" : ", пусто",
                        o->lit_by_vbios ? ", зажжён прошивкой" : "",
                        o->head >= 0 ? ", головка занята" : "");
    if (!o->connected)
        return;
    if (o->edid_read)
        all_displays_kprint("    монитор %s, режим %ux%u\n\r",
                            o->name[0] ? o->name : "без имени", o->width,
                            o->height);
    else
        all_displays_kprint("    EDID не прочитался\n\r");
}

static void gpu_outputs(struct nvidia_card *card)
{
    struct nvidia_gsp_display d = nvidia_gsp_display(card, gpu_log_line);
    if (d.problem)
        all_displays_kprint("  опрос не удался: %s\n\r", d.problem);
    all_displays_kprint("  головок %u, маска %02x, выходов %d, подключены %04x\n\r",
                        d.heads, d.head_mask, d.count, d.connected);
    for (int i = 0; i < d.count; ++i)
        gpu_output_line(&d.outputs[i]);
    if (!d.problem)
        gpu_log_line("опрос выходов закончен");
}

static void gpu_second(struct nvidia_card *card)
{
    if (!nvidia_gsp_booted()) {
        const char *problem = nvidia_gsp_bring_up(card, gpu_log_line);
        if (problem) {
            all_displays_kprint("  GSP не поднялся: %s\n\r", problem);
            return;
        }
    }
    struct nvidia_second_screen s = nvidia_gsp_second_screen(card, gpu_log_line);
    if (s.ok) {
        gpu_log_line(s.cold ? "итог: внешний монитор включён (холодная головка 0)"
                            : "итог: второй монитор включён");
        all_displays_kprint(s.cold ? "  внешний экран %ux%u\n\r"
                                   : "  второй экран %ux%u\n\r",
                            s.width, s.height);
    } else {
        gpu_log_line("итог: второй монитор не включился");
        if (s.problem)
            gpu_log_line(s.problem);
    }
    gpu_save_gsp_logs();
    nvidia_gsp_watch(gpu_log_line);
    gpu_save_gsp_logs();
}

static void gpu_engines(struct nvidia_card *card)
{
    static struct nvidia_fifo_engine list[64];
    const char *problem = NULL;
    int n = nvidia_gsp_engines(card, list, 64, &problem, gpu_log_line);
    for (int i = 0; i < n; ++i) {
        const struct nvidia_fifo_engine *e = &list[i];
        all_displays_kprint("  %s:", e->name[0] ? e->name : "?");
        for (int d = 0; d < NVIDIA_FIFO_ENGINE_DATA; ++d)
            all_displays_kprint(" %x", e->data[d]);
        all_displays_kprint(" pbdma");
        for (uint32_t p = 0; p < e->pbdmas; ++p)
            all_displays_kprint(" %x", e->pbdma[p]);
        all_displays_kprint("\n\r");
    }
    if (problem)
        gpu_log_line(problem);
    else if (!n)
        gpu_log_line("таблица движков пустая");
}

static void gpu_chan(struct nvidia_card *card)
{
    struct nvidia_chan_test r = nvidia_gsp_channel_test(card, gpu_log_line);
    if (r.ok)
        all_displays_kprint("  итог: канал живой (chid %u, runlist %u, %u мс)\n\r",
                            r.chid, r.runlist, r.ms);
    else
        all_displays_kprint("  итог: канал не заработал: %s\n\r",
                            r.problem ? r.problem : "?");
}

static void gpu_ce(struct nvidia_card *card, const char *tok2)
{
    if (tok2 && (strcmp(tok2, "on") == 0 || strcmp(tok2, "off") == 0)) {
        const char *err = nvidia_ce_set_present(strcmp(tok2, "on") == 0);
        if (err)
            all_displays_kprint("  %s\n\r", err);
        else
            all_displays_kprint("  кадр идёт через %s\n\r",
                                nvidia_ce_present_on() ? "копировщик" : "BAR1");
        return;
    }
    struct nvidia_ce_test r = nvidia_gsp_copy_test(card, gpu_log_line);
    if (r.ok)
        all_displays_kprint("  итог: копировщик работает (процессор %u мс %u МБ/с, "
                            "копировщик %u мс %u МБ/с), включить: gpu ce on\n\r",
                            r.cpu_ms, r.cpu_mbs, r.ce_ms, r.ce_mbs);
    else
        all_displays_kprint("  итог: копировщик не заработал: %s\n\r",
                            r.problem ? r.problem : "?");
}

static void gpu_token(const char **cursor, char *tok, size_t cap)
{
    const char *p = *cursor;
    while (*p == ' ')
        ++p;
    size_t k = 0;
    while (*p && *p != ' ' && k + 1 < cap)
        tok[k++] = *p++;
    tok[k] = 0;
    while (*p && *p != ' ')
        ++p;
    *cursor = p;
}

static void cmd_gpu(const char *arg)
{
    char tok1[32], tok2[32];
    const char *cur = arg ? arg : "";
    gpu_token(&cur, tok1, sizeof(tok1));
    gpu_token(&cur, tok2, sizeof(tok2));

    int n = nvidia_card_count();
    if (!n) {
        all_displays_kprint("Видеокарт NVIDIA на шине нет\n\r");
        return;
    }
    bool state = strcmp(tok1, "state") == 0;
    bool vbios = strcmp(tok1, "vbios") == 0;
    bool layout = strcmp(tok1, "layout") == 0;
    bool fwsec = strcmp(tok1, "fwsec") == 0;
    bool gsp = strcmp(tok1, "gsp") == 0;
    bool gsp_go = gsp && strcmp(tok2, "yes") == 0;
    bool outputs = strcmp(tok1, "outputs") == 0;
    bool second = strcmp(tok1, "second") == 0 && strcmp(tok2, "yes") == 0;
    bool engines = strcmp(tok1, "engines") == 0;
    bool chan = strcmp(tok1, "chan") == 0;
    bool ce = strcmp(tok1, "ce") == 0;
    bool cursor = strcmp(tok1, "cursor") == 0;

    if (fwsec && strcmp(tok2, "yes") != 0) {
        all_displays_kprint("gpu fwsec пишет в карту и может погасить экран. "
                            "Запуск: gpu fwsec yes\n\r");
        return;
    }
    if (strcmp(tok1, "second") == 0 && strcmp(tok2, "yes") != 0) {
        all_displays_kprint("gpu second пишет в карту. Запуск: gpu second yes\n\r");
        return;
    }

    for (int i = 0; i < n; ++i) {
        struct nvidia_card *card = nvidia_card_get(i);
        if (!card)
            continue;
        gpu_card_line(card);
        if (!card->mmio_ok)
            continue;
        if (state)
            gpu_state(card);
        if (vbios)
            gpu_vbios(card);
        if (layout)
            gpu_layout(card);
        if (fwsec && strcmp(tok2, "yes") == 0)
            gpu_fwsec_yes(card);
        if (gsp)
            gpu_gsp(card, gsp_go);
        if (outputs)
            gpu_outputs(card);
        if (second)
            gpu_second(card);
        if (engines)
            gpu_engines(card);
        if (chan)
            gpu_chan(card);
        if (ce)
            gpu_ce(card, tok2);
        if (cursor) {
            if (!nvidia_disp_lit())
                gpu_second(card); /* нет каналов: сначала GSP и второй/внешний экран */
            const char *cerr = nvidia_disp_cursor_enable(gpu_log_line);
            gpu_log_line(cerr ? cerr : "аппаратный курсор включён");
        }
    }
}

static void execute_command(const char *cmd) {
    /* Пропуск начальных пробелов */
    while (*cmd == ' ') cmd++;

    if (*cmd == '\0') return;

    if (str_starts_with(cmd, "ping")) {
        const char *arg = cmd + 4;
        while (*arg == ' ') arg++;

        if (*arg == '\0') {
            all_displays_kprint("Usage: ping <ip|hostname>\n\r");
        } else {
            /* Отправляем 4 пакета */
            cmd_ping(arg, 4);
        }
    } else if (str_starts_with(cmd, "time")) {
        char time_str[64];
        time_format_now(time_str, sizeof(time_str));
        all_displays_kprint("System Time: %s\n\r", time_str);
    } else if (str_starts_with(cmd, "help")) {
        all_displays_kprint("Available commands:\n\r");
        all_displays_kprint("  ping <host>  - Send ICMP echo packets (supports IP, domains)\n\r");
        all_displays_kprint("  time         - Show current date and time (RTC / UTC)\n\r");
        all_displays_kprint("  help         - Show this help message\n\r");
        all_displays_kprint("  ls [path]    - List directory (default: current)\n\r");
        all_displays_kprint("  cat <path>   - Print file contents\n\r");
        all_displays_kprint("  mount        - List mounted filesystems\n\r");
        all_displays_kprint("  cd <path>    - Change directory\n\r");
        all_displays_kprint("  pwd          - Print working directory\n\r");
        all_displays_kprint("  parts [disk] - List partitions (MBR/GPT)\n\r");
        all_displays_kprint("  ps           - List processes\n\r");
        all_displays_kprint("  power        - Питание: адаптер и батарея (uACPI)\n\r");
        all_displays_kprint("  battery      - Состояние батареи (uACPI)\n\r");
        all_displays_kprint("  poweroff     - Выключить питание (ACPI S5)\n\r");
        all_displays_kprint("  reboot       - Перезагрузка (uACPI reset)\n\r");
        all_displays_kprint("  exec <path>  - Run ELF userspace program\n\r");
        all_displays_kprint("  gpu [state|vbios|layout|fwsec yes|gsp yes|outputs|second yes|engines|chan|ce|cursor] - NVIDIA/GSP\n\r");
        all_displays_kprint("  gfx demo     - Window manager/compositor demo (ESC exits)\n\r");
    } else if (str_starts_with(cmd, "ps")) {
        cmd_ps();
    } else if (str_starts_with(cmd, "exec")) {
        const char *arg = cmd + 4;
        while (*arg == ' ') arg++;
        cmd_exec(arg);
    } else if (str_starts_with(cmd, "ls")) {
        const char *arg = cmd + 2;
        while (*arg == ' ') arg++;
        cmd_ls(arg);
    } else if (str_starts_with(cmd, "cat")) {
        const char *arg = cmd + 3;
        while (*arg == ' ') arg++;
        if (*arg == '\0')
            all_displays_kprint("Usage: cat <path>\n\r");
        else
            cmd_cat(arg);
    } else if (str_starts_with(cmd, "mount")) {
        vfs_mount_list(mount_print_cb, NULL);
    } else if (str_starts_with(cmd, "cd")) {
        const char *arg = cmd + 2;
        while (*arg == ' ') arg++;
        if (*arg == '\0') arg = "/";
        int err = vfs_chdir(arg);
        if (err)
            all_displays_kprint("cd: %s (%d)\n\r", arg, err);
    } else if (str_starts_with(cmd, "parts")) {
        const char *arg = cmd + 5;
        while (*arg == ' ') arg++;
        cmd_parts(arg);
    } else if (str_starts_with(cmd, "poweroff")) {
        cmd_poweroff();
    } else if (str_starts_with(cmd, "reboot")) {
        cmd_reboot();
    } else if (str_starts_with(cmd, "battery")) {
        cmd_battery();
    } else if (str_starts_with(cmd, "power")) {
        cmd_power_status();
    } else if (str_starts_with(cmd, "pwd")) {
        char cwd[256];
        int err = vfs_getcwd(cwd, sizeof(cwd));
        if (err)
            all_displays_kprint("pwd: (%d)\n\r", err);
        else
            all_displays_kprint("%s\n\r", cwd);
    } else if (str_starts_with(cmd, "gpu")) {
        const char *arg = cmd + 3;
        while (*arg == ' ') arg++;
        cmd_gpu(arg);
    } else if (str_starts_with(cmd, "gfx")) {
        /* Демо менеджера синхронно: пока оно идёт, события ввода его. */
        udgfx_demo();
    } else {
        all_displays_kprint("Unknown command: %s (type 'help' for commands)\n\r", cmd);
    }
}

void shell_task(void) {
    inout_event_t ev;

    while (1) {
        if (inout_pop_event(&ev)) {
            /* 1. Клавиатура */
            if (ev.type == EV_KEY && (ev.code < BTN_MISC)) {
                if (ev.value == 1) { /* Нажатие */
                    uint32_t mods = inout_get_modifiers();
                    char c = inout_keycode_to_ascii(ev.code, mods);

                    if (ev.code == KEY_BACKSPACE) {
                        if (s_cmd_len > 0) {
                            s_cmd_len--;
                            s_cmd_buf[s_cmd_len] = '\0';
                            all_displays_kprint("\b \b");
                        }
                    } else if (ev.code == KEY_ENTER) {
                        all_displays_kprint("\n\r");
                        s_cmd_buf[s_cmd_len] = '\0';
                        
                        /* Выполняем накопленную команду */
                        execute_command(s_cmd_buf);

                        /* Сбрасываем буфер строки */
                        s_cmd_len = 0;
                        s_cmd_buf[0] = '\0';
                        print_shell_welcome();
                    } else if (c >= 32 && c <= 126) {
                        if (s_cmd_len < CMD_BUFFER_SIZE - 1) {
                            s_cmd_buf[s_cmd_len++] = c;
                            s_cmd_buf[s_cmd_len] = '\0';
                            all_displays_kprint("%c", c);
                        }
                    }
                }
            }
            /* 2. Мышь */
            else if (ev.type == EV_SYN) {
                int32_t x, y;
                inout_get_cursor(&x, &y);

                uint32_t buttons = inout_get_mouse_buttons();
                bool lmb = (buttons & 1) != 0;

                cursor_update(x, y, lmb);
            }
        } else {
            sched_yield();
        }
    }
}

void kterm_main(void *arg) {
    (void)arg;

    if (dump_of_framebuffer_request.response && dump_of_framebuffer_request.response->framebuffer_count > 0) {
        struct limine_framebuffer *fb = dump_of_framebuffer_request.response->framebuffers[0];
        cursor_init((uint32_t *)fb->address, (uint32_t)fb->width, (uint32_t)fb->height, (uint32_t)fb->pitch);
        inout_set_screen_bounds((int32_t)fb->width, (int32_t)fb->height);
    }

    s_cmd_len = 0;
    s_cmd_buf[0] = '\0';

    print_shell_welcome();
    shell_task();
}