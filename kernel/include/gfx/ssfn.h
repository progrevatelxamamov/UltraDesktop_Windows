/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - шрифты SSFN (Scalable Screen Font 2.0,
 * https://gitlab.com/bztsrc/scalable-font2): рендерер - оригинальный
 * однофайловый ssfn.h (gfx/ssfn2.h, MIT, bzt), файлы шрифтов - настоящий
 * формат SFN2 (.sfn, делает tools/make_ssfn.py через sfnconv), а не
 * самодельный формат. Здесь только тонкая обёртка под наш Painter:
 * глиф рендерится во временный premul-буфер и блитится с клипом.
 *
 * SSFN_MAXLINES обязателен до включения ssfn2.h: статическая память
 * контекста (без malloc), размер ssfn_tkn должен совпадать во всех TU.
 */
#ifndef GFX_SSFN_H
#define GFX_SSFN_H

#define SSFN_MAXLINES 1024

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <gfx/wm.h>
#include <gfx/ssfn2.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ud_font {
    ssfn_t ctx; /* upstream-контекст (~70 КБ, живёт в BSS) */
    const uint8_t *data;
    uint32_t size;
    int height;    /* высота строки при размере 16 (bbox h) */
    int baseline;  /* ascender при размере 16 (bbox top) */
    int space_adv; /* advance пробела при размере 16 */
    bool ready;
} ud_font_t;

extern const uint8_t ud_font_default[];
extern const uint32_t ud_font_default_len;

bool ud_font_init(ud_font_t *font, const uint8_t *data, uint32_t size);
bool ud_font_use_default(ud_font_t *font);
/* Ядро: читает файл через VFS целиком; buf_out остаётся у вызывающего. */
bool ud_font_load_file(const char *path, ud_font_t *font, uint8_t **buf_out);

int ud_font_text_width(const ud_font_t *font, const char *text, int scale);
int ud_font_line_height(const ud_font_t *font);

/* Рисует текст; (x, baseline_y) - старт пера и базовая линия. Возвращает
   x после последнего знака. */
int ud_painter_text(ud_painter_t *p, int x, int baseline_y, const char *text,
                    const ud_font_t *font, ud_color color, int scale);

uint32_t ud_utf8_decode(const char **pp);

#ifdef __cplusplus
}
#endif

#endif /* GFX_SSFN_H */
