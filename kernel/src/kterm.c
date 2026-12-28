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
#include <string.h>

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
        all_displays_kprint("  exec <path>  - Run ELF userspace program\n\r");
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
    } else if (str_starts_with(cmd, "pwd")) {
        char cwd[256];
        int err = vfs_getcwd(cwd, sizeof(cwd));
        if (err)
            all_displays_kprint("pwd: (%d)\n\r", err);
        else
            all_displays_kprint("%s\n\r", cwd);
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