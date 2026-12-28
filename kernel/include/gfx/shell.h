/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - оболочка в стиле Windows 10: панель задач с кнопкой
 * «Пуск», меню Пуск (список + плитки), часы. Создаётся один раз после
 * udwm_init (fbdriver), окна держатся в TOPMOST-слое WM.
 */
#ifndef GFX_SHELL_H
#define GFX_SHELL_H

#ifdef __cplusplus
extern "C" {
#endif

/* Создать панель задач. Вызывать после udwm_init и udwm_set_font. */
struct ud_font;
void udshell_set_font(const struct ud_font *font);
void udshell_attach(void);
void udshell_detach(void);
/* Для тестов/диагностики: имя последнего запущенного из Пуска. */
const char *udshell_last_launched(void);

#ifdef __cplusplus
}
#endif

#endif /* GFX_SHELL_H */
