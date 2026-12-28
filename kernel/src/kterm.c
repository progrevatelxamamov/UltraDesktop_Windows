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

/* Диспетчер команд */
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