/* Синий экран смерти: рисует ошибку на framebuffer напрямую,
 * не полагаясь на планировщик/драйверы/консоли (часть из них может
 * быть мертва). Никогда не возвращает. */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <cpu/idt.h>
#include <services/bsod.h>
#include <flanterm/flanterm.h>
#include <limine.h>

extern struct flanterm_context *flaterms_context[64];

static volatile struct limine_framebuffer_request bsod_fb_request = {
    .id       = LIMINE_FRAMEBUFFER_REQUEST_ID,
    .revision = 0,
    .response = NULL,
};

__attribute__((noreturn)) static void bsod_halt(void)
{
    for (;;) __asm__ volatile("cli; hlt");
}

static size_t bsod_strlen(const char *s)
{
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

static void bsod_append(char *dst, size_t cap, size_t *n, const char *src)
{
    if (!src) return;
    while (*src && *n + 1 < cap)
        dst[(*n)++] = *src++;
}

static void bsod_append_hex(char *dst, size_t cap, size_t *n, uint64_t v)
{
    static const char hexd[] = "0123456789abcdef";
    char tmp[20];
    int t = 0;
    tmp[t++] = '0'; tmp[t++] = 'x';
    for (int shift = 60; shift >= 0; shift -= 4)
        tmp[t++] = hexd[(v >> shift) & 0xF];
    tmp[t] = 0;
    bsod_append(dst, cap, n, tmp);
}

static void bsod_fill(uint32_t color)
{
    struct limine_framebuffer *fb =
        (bsod_fb_request.response && bsod_fb_request.response->framebuffer_count > 0)
            ? bsod_fb_request.response->framebuffers[0]
            : NULL;
    if (!fb) return;
    uint64_t w = fb->width, h = fb->height, pitch = fb->pitch;
    volatile uint8_t *base = (volatile uint8_t *)fb->address;
    for (uint64_t y = 0; y < h; y++) {
        volatile uint32_t *row = (volatile uint32_t *)(base + y * pitch);
        for (uint64_t x = 0; x < w; x++)
            row[x] = color;
    }
}

__attribute__((noreturn)) static void bsod_show(const char *text)
{
    /* сначала синий экран целиком, затем текст поверх */
    bsod_fill(0xAA0000u);
    for (int i = 0; i < 64; i++) {
        if (flaterms_context[i]) {
            flanterm_write(flaterms_context[i], text, bsod_strlen(text));
            break;
        }
    }
    bsod_halt();
}

__attribute__((noreturn)) void bsod_panic(const char *reason, const char *detail)
{
    static char buf[1024];
    size_t n = 0;
    buf[0] = 0;
    bsod_append(buf, sizeof(buf), &n, "\r\n\r\n  *** ULTRAOS: CRITICAL ERROR ***\r\n\r\n");
    bsod_append(buf, sizeof(buf), &n, "  ");
    bsod_append(buf, sizeof(buf), &n, reason ? reason : "unknown critical error");
    bsod_append(buf, sizeof(buf), &n, "\r\n");
    if (detail) {
        bsod_append(buf, sizeof(buf), &n, "  ");
        bsod_append(buf, sizeof(buf), &n, detail);
        bsod_append(buf, sizeof(buf), &n, "\r\n");
    }
    buf[n] = 0;
    bsod_show(buf);
}

__attribute__((noreturn)) void bsod_panic_frame(struct interrupt_frame *frame, const char *reason)
{
    static char buf[1024];
    size_t n = 0;
    buf[0] = 0;
    uint64_t cr2 = 0;
    __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));

    bsod_append(buf, sizeof(buf), &n, "\r\n\r\n  *** ULTRAOS: CRITICAL ERROR ***\r\n\r\n");
    bsod_append(buf, sizeof(buf), &n, "  ");
    bsod_append(buf, sizeof(buf), &n, reason ? reason : "kernel exception");
    bsod_append(buf, sizeof(buf), &n, "\r\n");
    if (frame) {
        bsod_append(buf, sizeof(buf), &n, "  vector=");
        bsod_append_hex(buf, sizeof(buf), &n, frame->vector);
        bsod_append(buf, sizeof(buf), &n, "  rip=");
        bsod_append_hex(buf, sizeof(buf), &n, frame->rip);
        bsod_append(buf, sizeof(buf), &n, "  err=");
        bsod_append_hex(buf, sizeof(buf), &n, frame->error_code);
        bsod_append(buf, sizeof(buf), &n, "\r\n  cr2=");
        bsod_append_hex(buf, sizeof(buf), &n, cr2);
        bsod_append(buf, sizeof(buf), &n, "\r\n");
    }
    buf[n] = 0;
    bsod_show(buf);
}
