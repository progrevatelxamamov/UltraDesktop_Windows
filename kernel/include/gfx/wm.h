/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - оконный менеджер и композитор (ядро, не оболочка).
 *
 * Архитектура как в ЫвакОС, интерфейс наш и на C:
 *  - каждое окно держит свою поверхность в клиентских пикселях и рисует
 *    само (paint-колбэк) либо получает кадры от Linux-программы через
 *    /dev/window (frame_driven);
 *  - wm_step() опрашивает ввод, гоняет таймеры и анимации, перерисовывает
 *    грязные окна в их поверхности и собирает только повреждённые области
 *    в задний буфер, затем отдаёт их present-колбэку;
 *  - анимации: открытие (glide/fade/zoom), сворачивание (лампа/zoom/fade),
 *    растяжение - через построчную деформацию Warp, как в ЫвакОС.
 * Оболочка (рабочий стол, панель, приложения) здесь не живёт: это следующий
 * слой, который пишем сами поверх этого API.
 */
#ifndef GFX_WM_H
#define GFX_WM_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Базовые типы                                                        */
/* ------------------------------------------------------------------ */

typedef uint32_t ud_color; /* 0xAARRGGBB, в поверхностях - премультиплицирован */

#define UD_RGB(r, g, b) ((ud_color)0xFF000000u | ((ud_color)(r) << 16) | \
                         ((ud_color)(g) << 8) | (ud_color)(b))
#define UD_RGBA(r, g, b, a) (((ud_color)(a) << 24) | ((ud_color)(r) << 16) | \
                             ((ud_color)(g) << 8) | (ud_color)(b))

typedef struct {
    int x, y, w, h;
} ud_rect;

typedef struct {
    uint32_t *px; /* премультиплицированные ARGB */
    int w, h;
    int stride; /* в пикселях */
} ud_surface;

static inline ud_rect ud_rect_make(int x, int y, int w, int h)
{
    ud_rect r;
    r.x = x; r.y = y; r.w = w; r.h = h;
    return r;
}
static inline int ud_rect_right(ud_rect r) { return r.x + r.w; }
static inline int ud_rect_bottom(ud_rect r) { return r.y + r.h; }
static inline bool ud_rect_empty(ud_rect r) { return r.w <= 0 || r.h <= 0; }
static inline bool ud_rect_contains(ud_rect r, int px, int py)
{
    return px >= r.x && px < r.x + r.w && py >= r.y && py < r.y + r.h;
}
static inline ud_rect ud_rect_offset(ud_rect r, int dx, int dy)
{
    r.x += dx; r.y += dy;
    return r;
}
static inline ud_rect ud_rect_inset(ud_rect r, int d)
{
    r.x += d; r.y += d; r.w -= 2 * d; r.h -= 2 * d;
    return r;
}

/* Поверхности и смешивание (gfx.c) */
bool ud_surface_alloc(ud_surface *s, int w, int h);
void ud_surface_free(ud_surface *s);
void ud_surface_clear(ud_surface *s, uint32_t packed_premul);
ud_color ud_premul(ud_color c);
uint32_t ud_over(uint32_t dst_premul, uint32_t src_premul);
uint32_t ud_over_alpha(uint32_t dst_premul, uint32_t src_premul, int alpha255);
int ud_rounded_cov(int x, int y, int w, int h, int radius); /* 0..255 для пикселя внутри rect */

/* ------------------------------------------------------------------ */
/* Рисовальщик по поверхности окна или заднему буферу                  */
/* ------------------------------------------------------------------ */

typedef struct {
    ud_surface *surf;
    ud_rect clip; /* в пикселях поверхности */
    int ox, oy;
    uint32_t alpha; /* 0..255 */
} ud_painter_t;

void ud_painter_init(ud_painter_t *p, ud_surface *surf);
void ud_painter_clip(ud_painter_t *p, ud_rect local);
void ud_painter_translate(ud_painter_t *p, int dx, int dy);
void ud_painter_set_alpha(ud_painter_t *p, uint32_t alpha);

void ud_fill_rect(ud_painter_t *p, ud_rect r, ud_color c);
void ud_fill_rounded(ud_painter_t *p, ud_rect r, int radius, ud_color c);
void ud_fill_gradient_v(ud_painter_t *p, ud_rect r, ud_color top, ud_color bottom);
void ud_fill_circle(ud_painter_t *p, int cx, int cy, int radius, ud_color c);
void ud_blend_pixel(ud_painter_t *p, int x, int y, ud_color c);
void ud_draw_soft_shadow(ud_painter_t *p, ud_rect frame, int radius, int blur, uint32_t base_alpha);

void ud_blit(ud_painter_t *p, const ud_surface *src, int x, int y);
void ud_blit_part(ud_painter_t *p, const ud_surface *src, ud_rect src_rect, int x, int y);
void ud_blit_scaled(ud_painter_t *p, ud_rect dst, const ud_surface *src);

/* ------------------------------------------------------------------ */
/* Окна                                                                */
/* ------------------------------------------------------------------ */

enum {
    UDWF_DECOR = 1 << 0,
    UDWF_RESIZE = 1 << 1,
    UDWF_POPUP = 1 << 2,
    UDWF_TOPMOST = 1 << 3,
    UDWF_MODAL = 1 << 4,
    UDWF_NOSHADOW = 1 << 5,
    UDWF_NOFOCUS = 1 << 6
};
#define UDWF_NORMAL (UDWF_DECOR | UDWF_RESIZE)

#define UDWM_TITLE_H 32
#define UDWM_BORDER 2
#define UDWM_RADIUS 0
#define UDWM_SHADOW_MARGIN 28

enum { UDMOUSE_MOVE = 1, UDMOUSE_DOWN = 2, UDMOUSE_UP = 3, UDMOUSE_WHEEL = 4 };
enum {
    UDBTN_LEFT = 1,
    UDBTN_MIDDLE = 2,
    UDBTN_RIGHT = 4
};

typedef struct {
    int type;
    int x, y; /* клиентские координаты */
    int button; /* UDBTN_* */
    int buttons;
    int wheel; /* щелчки, >0 вверх */
    int clicks;
    uint32_t mods;
} ud_mouse_event_t;

typedef struct {
    uint32_t cp; /* ASCII/код символа */
    uint16_t keycode; /* код inoutservice (KEY_*) */
    uint8_t mods;
    bool down;
} ud_key_event_t;

typedef struct ud_window ud_window_t;
typedef void (*ud_paint_fn)(ud_window_t *win, ud_painter_t *p);
typedef void (*ud_mouse_fn)(ud_window_t *win, const ud_mouse_event_t *e);
typedef bool (*ud_key_fn)(ud_window_t *win, const ud_key_event_t *e);
typedef void (*ud_timer_fn)(ud_window_t *win);

/* Построчная деформация окна на время анимации (лампа, зум, растяжение). */
typedef struct {
    int src; /* строка окна в точках кадра, -1 пусто */
    int x0, x1;
} ud_warp_row_t;

typedef struct {
    ud_rect bounds;
    ud_warp_row_t *rows;
    int cap, count;
} ud_warp_t;

struct ud_window {
    ud_rect frame; /* рамка на экране, включая декор */
    uint32_t flags;
    char title[64];
    ud_surface surf; /* клиентская область, пиксели 1:1 кадровому буферу */
    bool surf_owned;

    ud_paint_fn paint;
    ud_mouse_fn on_mouse;
    ud_key_fn on_key;
    ud_timer_fn on_timer;
    void *user;

    bool visible, minimized, maximized, dead;
    ud_rect restore_frame;
    ud_window_t *owner;

    /* Грязные области поверхности (в координатах surf). */
    bool dirty_all;
    ud_rect dirty[8];
    int ndirty;

    /* Анимация: kind 0 нет, 1 открытие, 2 закрытие, 3 сворачивание,
       4 разворачивание, 5 растяжение. */
    uint64_t anim_t0;
    int anim_kind;
    ud_rect anim_from;
    int anim_dx, anim_dy;
    uint32_t opacity; /* 0..255 */
    ud_warp_t warp;
    bool warping;
    ud_surface warp_surf; /* цельный кадр (декор+клиент) для warp-анимаций */

    int timer_ms;
    uint64_t next_timer;

    /* Окно программы Linux (/dev/window): кадры пишет клиент. */
    bool frame_driven;
    void *client_ctx;
    uint8_t client_cursor; /* UDW_CUR_*: вид указателя над окном */

    int id;
    uint64_t last_focus_ms;
};

/* Анимации как в настройках ЫвакОС. */
enum { UDOPEN_GLIDE = 0, UDOPEN_FADE = 1, UDOPEN_ZOOM = 2, UDOPEN_NONE = 3 };
enum { UDMIN_LAMP = 0, UDMIN_ZOOM = 1, UDMIN_FADE = 2, UDMIN_NONE = 3 };

typedef struct {
    int speed_pct; /* 100 = базовая скорость, 0 = мгновенно */
    int open_kind;
    int min_kind;
    bool popup_fade;
    bool popup_slide;
    bool notify_slide;
} ud_anim_config_t;

/* Present: задний буфер (премультиплицированный ARGB), повреждённый кусок. */
typedef void (*ud_present_fn)(void *ctx, const ud_surface *back, ud_rect rect);
/* Куда сворачивать окно (значок панели): true и rect заполнен. */
typedef bool (*ud_min_target_fn)(ud_window_t *win, ud_rect *icon);

uint64_t udwm_now_ms(void); /* в ядре - sched_get_time_ns, в тесте - своя */

int udwm_init(int width, int height, ud_present_fn present, void *present_ctx);
void udwm_shutdown(void);
int udwm_screen_w(void);
int udwm_screen_h(void);
/* Мониторы виртуального рабочего стола: maximize работает на экране
 * окна, а не на всём объединённом столе. Задаёт fbdriver при init. */
void udwm_set_monitors(const ud_rect *rects, int n);
int udwm_monitor_count(void);
ud_rect udwm_monitor_rect(int i);
ud_rect udwm_monitor_at(int x, int y);
/* Хук клавиши Win (META): оболочка вешает на него меню Пуск. */
void udwm_set_meta_hook(void (*fn)(void));
typedef struct ud_font ud_font_t; /* gfx/ssfn.h */
void udwm_set_font(const ud_font_t *font);
void udwm_set_anim_config(const ud_anim_config_t *cfg);
void udwm_set_minimize_target(ud_min_target_fn fn);
void udwm_set_software_cursor(bool on);
int udwm_anim_ms(int base_ms);

ud_window_t *udwm_create(const char *title, int client_w, int client_h, uint32_t flags);
void udwm_add(ud_window_t *win, bool focus);
void udwm_destroy(ud_window_t *win); /* немедленно, без анимации */
void udwm_close(ud_window_t *win); /* с анимацией; клиентским окнам - событие */
void udwm_set_frame(ud_window_t *win, ud_rect frame);
void udwm_set_client_size(ud_window_t *win, int w, int h);
bool udwm_resize_client(ud_window_t *win, int w, int h); /* для frame_driven */
void udwm_invalidate(ud_window_t *win);
void udwm_invalidate_rect(ud_window_t *win, ud_rect client_rect);
void udwm_focus(ud_window_t *win);
ud_window_t *udwm_focused(void);
void udwm_raise(ud_window_t *win);
void udwm_minimize(ud_window_t *win);
void udwm_restore(ud_window_t *win);
void udwm_toggle_maximize(ud_window_t *win);
int udwm_window_count(void);
void udwm_destroy_all(void);
/* Перечисление живых окон снизу вверх; снимок списка на момент вызова. */
void udwm_foreach(void (*cb)(ud_window_t *win, void *ctx), void *ctx);
void udwm_damage_all(void);
void udwm_damage(ud_rect screen_rect);

/* Один шаг менеджера: ввод, таймеры, анимации, перерисовка грязных окон,
   сборка повреждённых областей в задний буфер и present. */
void udwm_step(void);

/* Ввод извне (ядро зовёт это из опроса inoutservice; тест - напрямую). */
void udwm_inject_motion(int x, int y);
void udwm_inject_button(int button, bool down);
void udwm_inject_wheel(int clicks);
void udwm_inject_key(uint16_t keycode, uint32_t cp, uint32_t mods, bool down);

/* Доступ к заднему буферу и клиентским поверхностям - только чтение. */
typedef struct {
    int x, y;
} ud_point_t;

ud_rect udwm_client_rect(const ud_window_t *win);
ud_point_t udwm_to_client(const ud_window_t *win, int sx, int sy);

/* ------------------------------------------------------------------ */
/* /dev/window: разбор потока клиента вынесен в window_dev.c          */
/* ------------------------------------------------------------------ */

struct vfs_file;
struct udw_conn;

struct udw_conn *udwin_conn_for_file(struct vfs_file *file);
void udwin_conn_close(struct udw_conn *conn);
/* Возвраты - long: так ssize_t определяет наш <fs/vfs.h>, не таща его сюда. */
long udwin_dev_read(struct vfs_file *file, void *buf, size_t count);
long udwin_dev_write(struct vfs_file *file, const void *buf, size_t count);
int udwin_dev_release(struct vfs_file *file);
/* poll(): POLLIN пока очередь событий не пуста; POLLOUT всегда (write не блокируется). */
unsigned udwin_dev_poll(struct vfs_file *file, unsigned events);
/* Вид указателя над клиентским окном (UDW_CUR_*). */
void udwm_set_client_cursor(ud_window_t *win, uint8_t kind);

/* Демо менеджера для kterm: `gfx demo`. */
void udgfx_demo(void);
/* Инициализация из Limine-кадра: бэкенд present в fbdriver.c. */
int udgfx_init_from_bootfb(void);
/* Зеркалирование: второй выход показывает копию первого экрана (fbdriver). */
void udgfx_set_mirror(bool on);
bool udgfx_mirror(void);
void udgfx_clear_bootfb(void);

#ifdef __cplusplus
}
#endif

#endif /* GFX_WM_H */
