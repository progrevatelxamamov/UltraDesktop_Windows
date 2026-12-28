/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - шрифты SSFN 2.0 на наш Painter.
 * Рендерер: оригинальный ssfn.h (include/gfx/ssfn2.h, MIT, bzt;
 * https://gitlab.com/bztsrc/scalable-font2) в статическом режиме
 * SSFN_MAXLINES - без malloc в ядре. Файлы: настоящий SFN2 (.sfn),
 * встроенный запасной - default.sfn (DejaVuSans 16px bitmap,
 * латиница+кириллица), генерируется tools/make_ssfn.py (sfnconv).
 */
#define SSFN_IMPLEMENTATION
#include <gfx/ssfn.h>
#include <string.h>

#ifndef UDWM_HOST_TEST
#include <mm/malloc.h>
#include <fs/vfs.h>
#else
#include <stdlib.h>
#endif

#define UD_FONT_PX 16

static bool font_select(ud_font_t *f, int scale)
{
    if (!f || !f->ready)
        return false;
    if (scale < 1)
        scale = 1;
    return ssfn_select(&f->ctx, SSFN_FAMILY_ANY, NULL, 0,
                       UD_FONT_PX * scale) == SSFN_OK;
}

bool ud_font_init(ud_font_t *font, const uint8_t *data, uint32_t size)
{
    int w, h, left, top;
    if (!font || !data || size < sizeof(ssfn_font_t))
        return false;
    memset(font, 0, sizeof(*font));
    if (ssfn_load(&font->ctx, (const void *)data) != SSFN_OK)
        return false;
    font->data = data;
    font->size = size;
    font->ready = true;
    if (!font_select(font, 1))
        return false;
    /* Метрики канонического размера 16 для центровки в WM/shell. */
    font->height = ((const ssfn_font_t *)data)->height;
    font->baseline = ((const ssfn_font_t *)data)->baseline;
    if (ssfn_bbox(&font->ctx, "H", &w, &h, &left, &top) == SSFN_OK) {
        font->height = h;
        font->baseline = top;
    }
    if (ssfn_bbox(&font->ctx, " ", &w, &h, &left, &top) == SSFN_OK)
        font->space_adv = w;
    return true;
}

bool ud_font_use_default(ud_font_t *font)
{
    return ud_font_init(font, ud_font_default, ud_font_default_len);
}

#ifndef UDWM_HOST_TEST
bool ud_font_load_file(const char *path, ud_font_t *font, uint8_t **buf_out)
{
    struct vfs_stat st;
    int fd;
    uint8_t *buf;
    uint32_t got = 0;
    if (buf_out)
        *buf_out = NULL;
    fd = vfs_open(path, O_RDONLY, 0);
    if (fd < 0)
        return false;
    if (vfs_fstat(fd, &st) != 0 || st.size == 0 || st.size > (1u << 24)) {
        vfs_close(fd);
        return false;
    }
    buf = (uint8_t *)malloc((size_t)st.size);
    if (!buf) {
        vfs_close(fd);
        return false;
    }
    while (got < st.size) {
        ssize_t n = vfs_read(fd, buf + got, (size_t)st.size - got);
        if (n <= 0) {
            free(buf);
            vfs_close(fd);
            return false;
        }
        got += (uint32_t)n;
    }
    vfs_close(fd);
    if (!ud_font_init(font, buf, got)) {
        free(buf);
        return false;
    }
    if (buf_out)
        *buf_out = buf;
    else
        free(buf);
    return true;
}
#endif

uint32_t ud_utf8_decode(const char **pp)
{
    const uint8_t *s = (const uint8_t *)*pp;
    uint32_t cp;
    int len, i;
    if (!*s)
        return 0;
    if (s[0] < 0x80) {
        *pp += 1;
        return s[0];
    }
    if ((s[0] & 0xE0) == 0xC0) {
        len = 2;
        cp = s[0] & 0x1F;
    } else if ((s[0] & 0xF0) == 0xE0) {
        len = 3;
        cp = s[0] & 0x0F;
    } else if ((s[0] & 0xF8) == 0xF0) {
        len = 4;
        cp = s[0] & 0x07;
    } else {
        *pp += 1;
        return '?';
    }
    for (i = 1; i < len; i++) {
        if ((s[i] & 0xC0) != 0x80) {
            *pp += 1;
            return '?';
        }
        cp = (cp << 6) | (s[i] & 0x3F);
    }
    *pp += len;
    return cp;
}

int ud_font_line_height(const ud_font_t *font)
{
    return font ? font->height : 0;
}

int ud_font_text_width(const ud_font_t *font, const char *text, int scale)
{
    ud_font_t *mf = (ud_font_t *)font;
    int w = 0, h, left, top;
    if (!font || !text || !font->ready)
        return 0;
    if (!font_select(mf, scale))
        return 0;
    if (ssfn_bbox(&mf->ctx, text, &w, &h, &left, &top) != SSFN_OK)
        return 0;
    return w;
}

/* Переиспользуемый premul-скретч под строку (GUI-поток один). */
static uint32_t *g_scratch;
static size_t g_scratch_cap;

static uint32_t *scratch_get(size_t need_px)
{
    if (need_px > g_scratch_cap) {
        uint32_t *nb = (uint32_t *)realloc(g_scratch, need_px * sizeof(uint32_t));
        if (!nb)
            return NULL;
        g_scratch = nb;
        g_scratch_cap = need_px;
    }
    return g_scratch;
}

int ud_painter_text(ud_painter_t *p, int x, int baseline_y, const char *text,
                    const ud_font_t *font, ud_color color, int scale)
{
    ud_font_t *mf = (ud_font_t *)font;
    ssfn_buf_t buf;
    ud_surface s;
    const char *sp;
    int w = 0, h = 0, left = 0, top = 0;
    uint32_t *scratch;
    size_t need;
    if (!p || !font || !text || !font->ready || !text[0])
        return x;
    if (scale < 1)
        scale = 1;
    if (!font_select(mf, scale))
        return x;
    if (ssfn_bbox(&mf->ctx, text, &w, &h, &left, &top) != SSFN_OK || w <= 0)
        return x;
    /* Запас по краям: глифы могут чуть выходить за bbox (AA, курсив). */
    w += 4;
    h += 4;
    need = (size_t)w * (size_t)h;
    scratch = scratch_get(need);
    if (!scratch)
        return x;
    memset(scratch, 0, need * sizeof(uint32_t));
    buf.ptr = (uint8_t *)scratch;
    buf.w = w;
    buf.h = h;
    buf.p = (uint16_t)(w * 4);
    buf.x = 2;
    buf.y = top + 2; /* ssfn: y - базовая линия */
    buf.fg = (uint32_t)color;
    buf.bg = 0;
    sp = text;
    while (*sp) {
        int n = ssfn_render(&mf->ctx, &buf, sp);
        if (n <= 0)
            break;
        sp += n;
    }
    /* scratch: premul (fg на прозрачном bg = cov * color), блит с клипом. */
    s.px = scratch;
    s.w = w;
    s.h = h;
    s.stride = w;
    ud_blit_part(p, &s, ud_rect_make(0, 0, w, h), x - 2, baseline_y - top - 2);
    return x + (w - 4);
}
