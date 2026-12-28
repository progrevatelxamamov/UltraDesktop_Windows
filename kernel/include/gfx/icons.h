/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - иконки программ: премультиплицированные ARGB 32x32,
 * источник tools/make_icons.py (те же картинки идут в osdata/icons как PNG).
 */
#ifndef GFX_ICONS_H
#define GFX_ICONS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *name;
    const uint32_t *px; /* premul ARGB, w*h */
    int w, h;
} ud_icon_t;

extern const ud_icon_t ud_icons[];
extern const int ud_icons_count;

const ud_icon_t *ud_icon_find(const char *name);

#ifdef __cplusplus
}
#endif

#endif /* GFX_ICONS_H */
