/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - оконный менеджер и композитор.
 *
 * Логика повторяет ui/wm.cpp ЫвакОС (damage-области, сборка кадра только в
 * повреждённых местах, анимации opening/minimize через построчную Warp,
 * easeOut в долях 1/256, те же длительности), интерфейс - наш, на C:
 * окна - структуры с колбэками, вывод - present-колбэк в заднем буфере.
 */
#include <gfx/wm.h>
#include <gfx/ssfn.h>
#include <gfx/udwin.h>
#include <string.h>

#ifndef UDWM_HOST_TEST
#include <mm/malloc.h>
#include <services/inoutservice.h>
#else
#include <stdlib.h>
#endif

extern uint64_t sched_get_time_ns(void);

/* События клиентских окон живут в window_dev.c. */
extern void udwin_deliver_mouse(ud_window_t *win, const ud_mouse_event_t *e);
extern void udwin_deliver_key(ud_window_t *win, const ud_key_event_t *e);
extern void udwin_deliver_resize(ud_window_t *win);
extern void udwin_deliver_close(ud_window_t *win);
extern void udwin_deliver_text(ud_window_t *win, uint32_t cp);

#ifndef UDWM_HOST_TEST
uint64_t udwm_now_ms(void)
{
    return sched_get_time_ns() / 1000000ull;
}
#endif

#define MAX_WINDOWS 64
#define MAX_DAMAGE 64
#define MAX_DIRTY 8

#define OPEN_MS 150
#define CLOSE_MS 110
#define ZOOM_MS 190
#define LAMP_MS 320
#define STRETCH_MS 190
#define ZOOM_FROM 210
#define LAMP_FADE_FROM 200

#define MOD_SHIFT 1u
#define MOD_CTRL 2u
#define MOD_ALT 4u
#define MOD_META 8u

/* Тема Windows 10: светлая полоса заголовка, тёмный текст, плоские
   кнопки-глифы справа, тонкая рамка, квадратные углы. */
#define COL_WALL_TOP UD_RGB(0, 99, 177)
#define COL_WALL_BOT UD_RGB(0, 47, 110)
#define COL_FRAME_ON UD_RGB(32, 32, 32)
#define COL_FRAME_OFF UD_RGB(190, 190, 190)
#define COL_TITLE_ON UD_RGB(255, 255, 255)
#define COL_TITLE_OFF UD_RGB(242, 242, 242)
#define COL_TEXT_ON UD_RGB(0, 0, 0)
#define COL_TEXT_OFF UD_RGB(102, 102, 102)
#define COL_BTN_HOVER UD_RGB(229, 229, 229)
#define COL_BTN_CLOSE_HOVER UD_RGB(232, 17, 35)
#define BTN_W 45

/* Зона захвата края окна для resize (рамка всего 2px - пальцем/мышью
 * по ней не попасть, поэтому зона шире и захватывается внутрь окна). */
#define RESIZE_GRAB 6
enum { EDGE_L = 1, EDGE_R = 2, EDGE_T = 4, EDGE_B = 8 };
#define RESIZE_MIN_CW 80
#define RESIZE_MIN_CH 48

typedef struct {
    ud_rect rects[MAX_DAMAGE];
    int count;
} ud_damage_t;

static struct {
    int scr_w, scr_h;
    ud_surface back;
    ud_window_t *order[MAX_WINDOWS]; /* снизу вверх */
    int n;
    ud_window_t *focused;
    ud_damage_t damage;
    ud_present_fn present;
    void *present_ctx;
    ud_anim_config_t anim;
    const ud_font_t *font;
    ud_window_t *hover_win;
    int hover_kind; /* -1 нет, 0 close, 1 max, 2 min */
    ud_min_target_fn min_target;
    bool sw_cursor;
    int mx, my;
    int buttons;
    uint32_t mods;
    ud_window_t *drag_win;
    int drag_dx, drag_dy;
    ud_window_t *resize_win;
    int resize_edges; /* биты EDGE_* */
    int resize_gx, resize_gy;
    ud_rect resize_from;
    ud_rect monitors[4];
    int nmonitors;
    void (*meta_hook)(void);
    uint64_t last_down_ms;
    ud_window_t *last_down_win;
    int last_down_x, last_down_y;
    uint64_t last_compose_ms;
    int next_id;
    bool cursor_rect_valid;
    ud_rect cursor_rect;
} g_wm;

static ud_rect rect_intersect(ud_rect a, ud_rect b)
{
    int x0 = a.x > b.x ? a.x : b.x;
    int y0 = a.y > b.y ? a.y : b.y;
    int x1 = a.x + a.w < b.x + b.w ? a.x + a.w : b.x + b.w;
    int y1 = a.y + a.h < b.y + b.h ? a.y + a.h : b.y + b.h;
    ud_rect r;
    r.x = x0;
    r.y = y0;
    r.w = x1 - x0;
    r.h = y1 - y0;
    if (r.w < 0)
        r.w = 0;
    if (r.h < 0)
        r.h = 0;
    return r;
}

static int imin2(int a, int b) { return a < b ? a : b; }
static int imax2(int a, int b) { return a > b ? a : b; }

static int title_h(const ud_window_t *w)
{
    return (w->flags & UDWF_DECOR) ? UDWM_TITLE_H : 0;
}

static int border_w(const ud_window_t *w)
{
    return (w->flags & UDWF_DECOR) ? UDWM_BORDER : 0;
}

static bool has_shadow(const ud_window_t *w)
{
    return (w->flags & UDWF_DECOR) && !(w->flags & UDWF_NOSHADOW) && !w->maximized;
}

static int resize_hit_of(const ud_window_t *w, int x, int y);

/* ------------------------------------------------------------------ */
/* Warp: построчная деформация окна (ui/warp.hpp ЫвакОС)               */
/* ------------------------------------------------------------------ */

static int warp_clamp(int v) { return v < 0 ? 0 : (v > 256 ? 256 : v); }
static int warp_smooth(int t)
{
    t = warp_clamp(t);
    return (t * t * (768 - 2 * t)) >> 16;
}
static int warp_lerp(int a, int b, int t)
{
    return a + (int)(((long long)(b - a) * t) / 256);
}

static ud_rect warp_rect(ud_rect a, ud_rect b, int t)
{
    ud_rect r;
    r.x = warp_lerp(a.x, b.x, t);
    r.y = warp_lerp(a.y, b.y, t);
    r.w = warp_lerp(a.x + a.w, b.x + b.w, t) - r.x;
    r.h = warp_lerp(a.y + a.h, b.y + b.h, t) - r.y;
    if (r.w < 1)
        r.w = 1;
    if (r.h < 1)
        r.h = 1;
    return r;
}

static ud_rect warp_shrunk(ud_rect r, int scale)
{
    ud_rect o;
    int w = r.w * scale / 256;
    int h = r.h * scale / 256;
    if (w < 1)
        w = 1;
    if (h < 1)
        h = 1;
    o.x = r.x + (r.w - w) / 2;
    o.y = r.y + (r.h - h) / 2;
    o.w = w;
    o.h = h;
    return o;
}

typedef void (*ud_shape_fn)(void *ctx, int s, int *y, int *x0, int *x1);

static void warp_build(ud_warp_t *w, ud_rect src, ud_shape_fn shape, void *ctx)
{
    int min_y = 1 << 30, max_y = -(1 << 30);
    int min_x = 1 << 30, max_x = -(1 << 30);
    int s, i;

    for (s = 0; s <= src.h; s++) {
        int y, x0, x1;
        shape(ctx, s, &y, &x0, &x1);
        if (y < min_y)
            min_y = y;
        if (y > max_y)
            max_y = y;
        if (x0 < min_x)
            min_x = x0;
        if (x1 > max_x)
            max_x = x1;
    }
    if (max_y <= min_y)
        max_y = min_y + 1;
    if (max_x <= min_x)
        max_x = min_x + 1;
    w->bounds = ud_rect_make(min_x, min_y, max_x - min_x, max_y - min_y);
    w->count = w->bounds.h < w->cap ? w->bounds.h : w->cap;
    for (i = 0; i < w->count; i++) {
        w->rows[i].src = -1;
        w->rows[i].x0 = 0;
        w->rows[i].x1 = 0;
    }
    {
        int top, x0, x1;
        shape(ctx, 0, &top, &x0, &x1);
        for (s = 0; s < src.h; s++) {
            int next_top, nx0, nx1;
            int a, b, r;
            shape(ctx, s + 1, &next_top, &nx0, &nx1);
            a = top - w->bounds.y;
            b = next_top - w->bounds.y;
            if (b <= a)
                b = a + 1;
            for (r = a < 0 ? 0 : a; r < b && r < w->count; r++) {
                w->rows[r].src = s;
                w->rows[r].x0 = x0;
                w->rows[r].x1 = x1 > x0 ? x1 : x0 + 1;
            }
            top = next_top;
            x0 = nx0;
            x1 = nx1;
        }
    }
}

struct warp_between_ctx {
    ud_rect r;
    int src_h;
};

static void shape_between(void *vctx, int s, int *y, int *x0, int *x1)
{
    struct warp_between_ctx *c = (struct warp_between_ctx *)vctx;
    int h = c->src_h ? c->src_h : 1;
    *y = c->r.y + (int)(((long long)s * c->r.h) / h);
    *x0 = c->r.x;
    *x1 = c->r.x + c->r.w;
}

static void warp_between(ud_warp_t *w, ud_rect src, ud_rect from, ud_rect to, int t)
{
    struct warp_between_ctx c;
    c.r = warp_rect(from, to, t);
    c.src_h = src.h;
    warp_build(w, src, shape_between, &c);
}

struct warp_lamp_ctx {
    ud_rect src;
    ud_rect icon;
    int t;
};

static void shape_lamp(void *vctx, int s, int *y, int *x0, int *x1)
{
    struct warp_lamp_ctx *c = (struct warp_lamp_ctx *)vctx;
    ud_rect src = c->src;
    ud_rect icon = c->icon;
    int t = c->t;
    int h = src.h ? src.h : 1;
    int ih = icon.h ? icon.h : 1;
    bool down = icon.y + icon.h / 2 >= src.y + src.h / 2;
    int along = s * 256 / h;
    int lead = down ? along : 256 - along;
    int squeeze = warp_smooth(t * 2 - (256 - lead) * 3 / 4);
    int fall = warp_smooth(t * 3 / 2 - (256 - lead) / 2);
    int src_y = src.y + (int)(((long long)s * src.h) / h);
    int icon_y = icon.y + (int)(((long long)s * icon.h) / ih);
    (void)ih;
    *y = warp_lerp(src_y, icon_y, fall);
    *x0 = warp_lerp(src.x, icon.x, squeeze);
    *x1 = warp_lerp(src.x + src.w, icon.x + icon.w, squeeze);
}

static void warp_lamp(ud_warp_t *w, ud_rect src, ud_rect icon, int t)
{
    struct warp_lamp_ctx c;
    c.src = src;
    c.icon = icon;
    c.t = t;
    warp_build(w, src, shape_lamp, &c);
}

/* ------------------------------------------------------------------ */
/* Геометрия окон                                                      */
/* ------------------------------------------------------------------ */

ud_rect udwm_client_rect(const ud_window_t *win)
{
    int b = border_w(win);
    int t = title_h(win);
    return ud_rect_make(win->frame.x + b, win->frame.y + t + b,
                        win->frame.w - 2 * b, win->frame.h - t - 2 * b);
}

ud_point_t udwm_to_client(const ud_window_t *win, int sx, int sy)
{
    ud_rect c = udwm_client_rect(win);
    ud_point_t p;
    p.x = sx - c.x;
    p.y = sy - c.y;
    return p;
}

static ud_rect anim_frame(const ud_window_t *w)
{
    if (w->warping)
        return w->warp.bounds;
    return ud_rect_offset(w->frame, w->anim_dx, w->anim_dy);
}

static ud_rect footprint(const ud_window_t *w)
{
    ud_rect f = anim_frame(w);
    if (has_shadow(w) && !w->warping)
        return ud_rect_inset(f, -UDWM_SHADOW_MARGIN);
    if (has_shadow(w))
        return ud_rect_inset(f, -UDWM_SHADOW_MARGIN);
    return f;
}

static bool shown(const ud_window_t *w)
{
    if (!w->visible || w->dead || !w->surf.px)
        return false;
    if (w->minimized && w->anim_kind != 3)
        return false;
    return true;
}

static int index_of(const ud_window_t *w)
{
    int i;
    for (i = 0; i < g_wm.n; i++)
        if (g_wm.order[i] == w)
            return i;
    return -1;
}

/* ------------------------------------------------------------------ */
/* Damage                                                              */
/* ------------------------------------------------------------------ */

void udwm_damage(ud_rect screen_rect)
{
    ud_rect r = rect_intersect(screen_rect,
                               ud_rect_make(0, 0, g_wm.scr_w, g_wm.scr_h));
    int i, j;
    if (ud_rect_empty(r))
        return;
    for (i = 0; i < g_wm.damage.count; i++) {
        ud_rect a = g_wm.damage.rects[i];
        if (r.x <= a.x + a.w && a.x <= r.x + r.w &&
            r.y <= a.y + a.h && a.y <= r.y + r.h) {
            int x0 = imin2(a.x, r.x);
            int y0 = imin2(a.y, r.y);
            int x1 = imax2(a.x + a.w, r.x + r.w);
            int y1 = imax2(a.y + a.h, r.y + r.h);
            g_wm.damage.rects[i] = ud_rect_make(x0, y0, x1 - x0, y1 - y0);
            /* Слить всё, что теперь касается объединённого. */
            for (j = i + 1; j < g_wm.damage.count;) {
                ud_rect b = g_wm.damage.rects[j];
                ud_rect m = g_wm.damage.rects[i];
                if (m.x <= b.x + b.w && b.x <= m.x + m.w &&
                    m.y <= b.y + b.h && b.y <= m.y + m.h) {
                    int nx0 = imin2(m.x, b.x);
                    int ny0 = imin2(m.y, b.y);
                    int nx1 = imax2(m.x + m.w, b.x + b.w);
                    int ny1 = imax2(m.y + m.h, b.y + b.h);
                    g_wm.damage.rects[i] = ud_rect_make(nx0, ny0, nx1 - nx0, ny1 - ny0);
                    g_wm.damage.rects[j] = g_wm.damage.rects[g_wm.damage.count - 1];
                    g_wm.damage.count--;
                } else {
                    j++;
                }
            }
            return;
        }
    }
    if (g_wm.damage.count < MAX_DAMAGE)
        g_wm.damage.rects[g_wm.damage.count++] = r;
}

void udwm_damage_all(void)
{
    g_wm.damage.count = 0;
    g_wm.damage.rects[0] = ud_rect_make(0, 0, g_wm.scr_w, g_wm.scr_h);
    g_wm.damage.count = 1;
}

/* ------------------------------------------------------------------ */
/* Жизненный цикл окон                                                 */
/* ------------------------------------------------------------------ */

static void drop_warp(ud_window_t *w)
{
    free(w->warp.rows);
    w->warp.rows = NULL;
    w->warp.cap = w->warp.count = 0;
    w->warping = false;
}

static bool ensure_warp(ud_window_t *w)
{
    int cap;
    if (w->warp.rows)
        return true;
    cap = g_wm.scr_h + 64;
    w->warp.rows = (ud_warp_row_t *)malloc((size_t)cap * sizeof(ud_warp_row_t));
    if (!w->warp.rows)
        return false;
    w->warp.cap = cap;
    return true;
}

static void refocus_from(ud_window_t *gone)
{
    int i;
    if (g_wm.focused != gone)
        return;
    g_wm.focused = NULL;
    for (i = g_wm.n - 1; i >= 0; i--) {
        ud_window_t *w = g_wm.order[i];
        if (w->visible && !w->dead && !w->minimized &&
            !(w->flags & UDWF_NOFOCUS)) {
            g_wm.focused = w;
            w->last_focus_ms = udwm_now_ms();
            break;
        }
    }
}

static void remove_from_list(ud_window_t *w)
{
    int i = index_of(w);
    if (i < 0)
        return;
    udwm_damage(footprint(w));
    if (g_wm.drag_win == w)
        g_wm.drag_win = NULL;
    if (g_wm.resize_win == w)
        g_wm.resize_win = NULL;
    for (; i + 1 < g_wm.n; i++)
        g_wm.order[i] = g_wm.order[i + 1];
    g_wm.n--;
    refocus_from(w);
}

static void free_window(ud_window_t *w)
{
    drop_warp(w);
    ud_surface_free(&w->warp_surf);
    if (w->surf_owned)
        ud_surface_free(&w->surf);
    else {
        w->surf.px = NULL;
    }
    free(w);
}

void udwm_destroy(ud_window_t *w)
{
    if (!w)
        return;
    remove_from_list(w);
    free_window(w);
}

ud_window_t *udwm_create(const char *title, int client_w, int client_h, uint32_t flags)
{
    ud_window_t *w = (ud_window_t *)malloc(sizeof(ud_window_t));
    int i;
    if (!w)
        return NULL;
    memset(w, 0, sizeof(*w));
    w->flags = flags;
    w->visible = true;
    w->opacity = 255;
    w->id = ++g_wm.next_id;
    if (title) {
        for (i = 0; i < 63 && title[i]; i++)
            w->title[i] = title[i];
        w->title[i] = 0;
    }
    {
        int b = (flags & UDWF_DECOR) ? UDWM_BORDER : 0;
        int t = (flags & UDWF_DECOR) ? UDWM_TITLE_H : 0;
        int fw = client_w + 2 * b;
        int fh = client_h + t + 2 * b;
        int fx = 60 + ((g_wm.next_id * 37) % 11) * 28;
        int fy = 50 + ((g_wm.next_id * 53) % 7) * 30;
        if (g_wm.scr_w > 0 && fx + fw > g_wm.scr_w - 20)
            fx = g_wm.scr_w - fw - 20;
        if (g_wm.scr_h > 0 && fy + fh > g_wm.scr_h - 20)
            fy = g_wm.scr_h - fh - 20;
        if (fx < 0)
            fx = 0;
        if (fy < 0)
            fy = 0;
        w->frame = ud_rect_make(fx, fy, fw, fh);
    }
    if (!ud_surface_alloc(&w->surf, client_w, client_h)) {
        free(w);
        return NULL;
    }
    w->surf_owned = true;
    w->restore_frame = w->frame;
    return w;
}

/* TOPMOST-окна (панель задач, меню Пуск) всегда выше обычных. */
static int win_tier(const ud_window_t *w)
{
    return (w->flags & UDWF_TOPMOST) ? 1 : 0;
}

static int tier_insert_pos(const ud_window_t *win)
{
    int i;
    if (win_tier(win) == 0) {
        for (i = 0; i < g_wm.n; i++)
            if (win_tier(g_wm.order[i]))
                return i;
    }
    return g_wm.n;
}

void udwm_add(ud_window_t *win, bool focus)
{
    int pos, i;
    if (!win || g_wm.n >= MAX_WINDOWS)
        return;
    pos = tier_insert_pos(win);
    for (i = g_wm.n; i > pos; i--)
        g_wm.order[i] = g_wm.order[i - 1];
    g_wm.order[pos] = win;
    g_wm.n++;
    if (focus && !(win->flags & UDWF_NOFOCUS))
        udwm_focus(win);
    /* Открытие: анимация по настройке (для всплывающих - fade/slide). */
    if (!win->frame_driven && g_wm.anim.open_kind != UDOPEN_NONE) {
        win->anim_kind = 1;
        win->anim_t0 = udwm_now_ms();
    }
    win->dirty_all = true;
    udwm_damage(footprint(win));
}

void udwm_set_frame(ud_window_t *win, ud_rect frame)
{
    if (!win)
        return;
    udwm_damage(footprint(win));
    win->frame = frame;
    win->restore_frame = frame;
    udwm_damage(footprint(win));
}

bool udwm_resize_client(ud_window_t *win, int w, int h)
{
    ud_surface ns;
    int b, t;
    ud_rect cr;
    if (!win || w <= 0 || h <= 0)
        return false;
    if (win->surf.w == w && win->surf.h == h)
        return true;
    if (!ud_surface_alloc(&ns, w, h))
        return false;
    cr = udwm_client_rect(win);
    if (win->surf.px) {
        int cw = imin2(win->surf.w, w);
        int ch = imin2(win->surf.h, h);
        int y;
        for (y = 0; y < ch; y++)
            memcpy(ns.px + (size_t)y * ns.stride,
                   win->surf.px + (size_t)y * win->surf.stride,
                   (size_t)cw * 4u);
    }
    udwm_damage(footprint(win));
    if (win->surf_owned)
        ud_surface_free(&win->surf);
    win->surf = ns;
    win->surf_owned = true;
    b = border_w(win);
    t = title_h(win);
    win->frame.w = w + 2 * b;
    win->frame.h = h + t + 2 * b;
    (void)cr;
    win->dirty_all = true;
    udwm_damage(footprint(win));
    if (win->frame_driven)
        udwin_deliver_resize(win);
    return true;
}

void udwm_set_client_size(ud_window_t *win, int w, int h)
{
    (void)udwm_resize_client(win, w, h);
}

void udwm_invalidate(ud_window_t *win)
{
    if (!win)
        return;
    win->dirty_all = true;
    udwm_damage(ud_rect_offset(udwm_client_rect(win), 0, 0));
}

void udwm_invalidate_rect(ud_window_t *win, ud_rect client_rect)
{
    ud_rect r;
    int i;
    if (!win)
        return;
    if (win->ndirty < MAX_DIRTY) {
        win->dirty[win->ndirty++] = client_rect;
    } else {
        win->dirty_all = true;
    }
    r = rect_intersect(client_rect, ud_rect_make(0, 0, win->surf.w, win->surf.h));
    if (!ud_rect_empty(r)) {
        ud_rect cr = udwm_client_rect(win);
        udwm_damage(ud_rect_offset(r, cr.x, cr.y));
    }
    (void)i;
}

void udwm_focus(ud_window_t *win)
{
    ud_window_t *old = g_wm.focused;
    if (g_wm.focused == win)
        return;
    g_wm.focused = win;
    if (win) {
        win->last_focus_ms = udwm_now_ms();
        udwm_raise(win);
    }
    if (old && old != win)
        udwm_damage(footprint(old));
    if (win)
        udwm_damage(footprint(win));
}

ud_window_t *udwm_focused(void)
{
    return g_wm.focused;
}

void udwm_raise(ud_window_t *win)
{
    int i = index_of(win);
    int pos, j;
    if (i < 0)
        return;
    for (; i + 1 < g_wm.n; i++)
        g_wm.order[i] = g_wm.order[i + 1];
    g_wm.n--;
    pos = tier_insert_pos(win);
    for (j = g_wm.n; j > pos; j--)
        g_wm.order[j] = g_wm.order[j - 1];
    g_wm.order[pos] = win;
    g_wm.n++;
}

int udwm_window_count(void)
{
    return g_wm.n;
}

void udwm_foreach(void (*cb)(ud_window_t *win, void *ctx), void *ctx)
{
    ud_window_t *snap[MAX_WINDOWS];
    int n = 0;
    int i;
    if (!cb)
        return;
    for (i = 0; i < g_wm.n && n < MAX_WINDOWS; i++) {
        ud_window_t *w = g_wm.order[i];
        if (w && !w->dead)
            snap[n++] = w;
    }
    for (i = 0; i < n; i++)
        cb(snap[i], ctx);
}

void udwm_destroy_all(void)
{
    while (g_wm.n > 0)
        udwm_destroy(g_wm.order[0]);
    g_wm.focused = NULL;
    udwm_damage_all();
}

/* ------------------------------------------------------------------ */
/* Анимации (как wm.cpp ЫвакОС: easeOut в 1/256, те же длительности)   */
/* ------------------------------------------------------------------ */

static uint32_t ease_out(uint32_t t)
{
    uint32_t it = 256 - t;
    return 256 - (it * it * it >> 16);
}

int udwm_anim_ms(int base_ms)
{
    if (g_wm.anim.speed_pct <= 0)
        return 0;
    return base_ms * g_wm.anim.speed_pct / 100;
}

static bool is_popup(const ud_window_t *w)
{
    return (w->flags & UDWF_POPUP) != 0;
}

static int duration_of(const ud_window_t *w)
{
    switch (w->anim_kind) {
    case 1:
        return g_wm.anim.open_kind == UDOPEN_ZOOM ? ZOOM_MS : OPEN_MS;
    case 2:
        return g_wm.anim.open_kind == UDOPEN_ZOOM ? ZOOM_MS : CLOSE_MS;
    case 3:
    case 4:
        if (g_wm.anim.min_kind == UDMIN_LAMP)
            return LAMP_MS;
        if (g_wm.anim.min_kind == UDMIN_ZOOM)
            return ZOOM_MS;
        return OPEN_MS;
    case 5:
        return STRETCH_MS;
    default:
        return OPEN_MS;
    }
}

static bool lamp_target(ud_window_t *w, ud_rect *icon)
{
    return g_wm.min_target && g_wm.min_target(w, icon) && !ud_rect_empty(*icon);
}

static bool shape_window(ud_window_t *w, uint32_t t)
{
    uint32_t e = ease_out(t);
    ud_rect icon;
    switch (w->anim_kind) {
    case 1:
        if (is_popup(w) || g_wm.anim.open_kind != UDOPEN_ZOOM)
            return false;
        if (!ensure_warp(w))
            return false;
        warp_between(&w->warp, w->frame, warp_shrunk(w->frame, ZOOM_FROM),
                     w->frame, (int)e);
        return true;
    case 2:
        if (is_popup(w) || g_wm.anim.open_kind != UDOPEN_ZOOM)
            return false;
        if (!ensure_warp(w))
            return false;
        warp_between(&w->warp, w->frame, w->frame,
                     warp_shrunk(w->frame, ZOOM_FROM), (int)e);
        return true;
    case 3:
    case 4: {
        int k = w->anim_kind == 3 ? (int)t : 256 - (int)t;
        if (g_wm.anim.min_kind == UDMIN_LAMP && lamp_target(w, &icon)) {
            if (!ensure_warp(w))
                return false;
            warp_lamp(&w->warp, w->frame, icon, k);
            return true;
        }
        if (g_wm.anim.min_kind != UDMIN_ZOOM)
            return false;
        if (!ensure_warp(w))
            return false;
        {
            ud_rect to = lamp_target(w, &icon) ? icon : warp_shrunk(w->frame, 80);
            warp_between(&w->warp, w->frame, w->frame, to, (int)ease_out((uint32_t)k));
        }
        return true;
    }
    case 5:
        if (!ensure_warp(w))
            return false;
        warp_between(&w->warp, w->frame, w->anim_from, w->frame, (int)e);
        return true;
    default:
        return false;
    }
}

static void fade_and_slide(ud_window_t *w, uint32_t t)
{
    uint32_t e = ease_out(t);
    bool popup = is_popup(w);
    w->anim_dx = 0;
    switch (w->anim_kind) {
    case 1: {
        bool fade = popup ? g_wm.anim.popup_fade : g_wm.anim.open_kind != UDOPEN_NONE;
        bool slide = popup ? g_wm.anim.popup_slide : g_wm.anim.open_kind == UDOPEN_GLIDE;
        w->opacity = fade ? (e * 255u / 256u) : 255;
        if (w->opacity > 255)
            w->opacity = 255;
        w->anim_dy = slide ? (int)((256 - e) * 14u / 256u) : 0;
        break;
    }
    case 2: {
        bool fade = popup ? g_wm.anim.popup_fade : g_wm.anim.open_kind != UDOPEN_NONE;
        bool slide = popup ? g_wm.anim.popup_slide : g_wm.anim.open_kind == UDOPEN_GLIDE;
        uint32_t v = fade ? (255u - t * 255u / 256u) : 255;
        w->opacity = v > 255 ? 255 : v;
        w->anim_dy = slide ? (int)(t * 8u / 256u) : 0;
        break;
    }
    case 3:
    case 4: {
        int k = w->anim_kind == 3 ? (int)t : 256 - (int)t;
        if (g_wm.anim.min_kind != UDMIN_FADE) {
            if (k < LAMP_FADE_FROM)
                w->opacity = 255;
            else
                w->opacity = (uint32_t)(255 - (k - LAMP_FADE_FROM) * 255 / (256 - LAMP_FADE_FROM));
            w->anim_dy = 0;
            break;
        }
        {
            uint32_t ek = ease_out((uint32_t)k);
            uint32_t v = 255u - ek * 255u / 256u;
            w->opacity = v > 255 ? 255 : v;
            w->anim_dy = (int)(ek * 60u / 256u);
        }
        break;
    }
    default:
        w->opacity = 255;
        w->anim_dy = 0;
        break;
    }
}

static void finish_animation(ud_window_t *w)
{
    int k = w->anim_kind;
    w->anim_kind = 0;
    w->opacity = 255;
    w->anim_dx = 0;
    w->anim_dy = 0;
    drop_warp(w);
    if (k == 2)
        w->dead = true;
    if (k == 3) {
        w->minimized = true;
        udwm_damage(footprint(w));
    }
}

static void tick_animations(void)
{
    uint64_t now = udwm_now_ms();
    int i;
    for (i = 0; i < g_wm.n; i++) {
        ud_window_t *w = g_wm.order[i];
        uint64_t dur, el;
        uint32_t t;
        ud_rect before;
        if (!w->anim_kind)
            continue;
        dur = (uint64_t)udwm_anim_ms(duration_of(w));
        el = now > w->anim_t0 ? now - w->anim_t0 : 0;
        t = (!dur || el >= dur) ? 256 : (uint32_t)(el * 256ull / dur);
        before = footprint(w);
        fade_and_slide(w, t);
        w->warping = t < 256 && shape_window(w, t);
        udwm_damage(before);
        udwm_damage(footprint(w));
        if (t >= 256)
            finish_animation(w);
    }
}

static void reap(void)
{
    int i = 0;
    while (i < g_wm.n) {
        ud_window_t *w = g_wm.order[i];
        if (!w->dead || w->anim_kind) {
            i++;
            continue;
        }
        udwm_destroy(w); /* не сдвигает i: следующий уже на этом месте */
    }
}

/* ------------------------------------------------------------------ */
/* Действия над окнами                                                 */
/* ------------------------------------------------------------------ */

void udwm_close(ud_window_t *w)
{
    if (!w || w->dead)
        return;
    if (w->frame_driven) {
        /* Крестик только просит: окно закрывает сама программа. */
        udwin_deliver_close(w);
        return;
    }
    if (g_wm.anim.open_kind == UDOPEN_NONE || udwm_anim_ms(CLOSE_MS) == 0) {
        w->dead = true;
        udwm_damage(footprint(w));
        return;
    }
    w->anim_kind = 2;
    w->anim_t0 = udwm_now_ms();
}

void udwm_minimize(ud_window_t *w)
{
    ud_rect icon;
    if (!w || w->dead || w->minimized)
        return;
    if (g_wm.anim.min_kind == UDMIN_NONE || udwm_anim_ms(LAMP_MS) == 0) {
        w->minimized = true;
        udwm_damage(footprint(w));
        if (g_wm.focused == w)
            refocus_from(w);
        return;
    }
    if ((g_wm.anim.min_kind == UDMIN_LAMP || g_wm.anim.min_kind == UDMIN_ZOOM) &&
        !lamp_target(w, &icon) && g_wm.anim.min_kind == UDMIN_LAMP) {
        /* Лампы без значка на панели нет -_fade. */
        w->anim_kind = 3;
        w->anim_t0 = udwm_now_ms();
        /* shape_window для лампы вернёт false, fade_and_slide даст fade,
           потому что min_kind сменили бы криво; вместо этого временно: */
        fade_and_slide(w, 0);
        return;
    }
    w->anim_kind = 3;
    w->anim_t0 = udwm_now_ms();
}

void udwm_restore(ud_window_t *w)
{
    if (!w || w->dead)
        return;
    if (!w->minimized && w->anim_kind != 3)
        return;
    w->minimized = false;
    if (g_wm.anim.min_kind == UDMIN_NONE || udwm_anim_ms(LAMP_MS) == 0) {
        udwm_damage(footprint(w));
        return;
    }
    w->anim_kind = 4;
    w->anim_t0 = udwm_now_ms();
    udwm_focus(w);
}

static ud_rect monitor_for_window(const ud_window_t *w)
{
    int cx = w->frame.x + w->frame.w / 2;
    int cy = w->frame.y + w->frame.h / 2;
    int i;
    for (i = 0; i < g_wm.nmonitors; i++)
        if (ud_rect_contains(g_wm.monitors[i], cx, cy))
            return g_wm.monitors[i];
    if (g_wm.nmonitors > 0)
        return g_wm.monitors[0];
    return ud_rect_make(0, 0, g_wm.scr_w, g_wm.scr_h);
}

void udwm_toggle_maximize(ud_window_t *w)
{
    ud_rect old, nw;
    ud_rect cr;
    if (!w || w->dead)
        return;
    old = w->frame;
    if (w->maximized) {
        nw = w->restore_frame;
        w->maximized = false;
    } else {
        w->restore_frame = w->frame;
        nw = monitor_for_window(w); /* свой экран, а не весь виртуальный стол */
        w->maximized = true;
    }
    w->anim_from = old;
    w->anim_kind = 5;
    w->anim_t0 = udwm_now_ms();
    /* Поверхность пересоздаём сразу на новый клиентский размер. */
    cr = udwm_client_rect(w);
    (void)cr;
    w->frame = nw;
    {
        int b = border_w(w);
        int t = title_h(w);
        int cw = nw.w - 2 * b;
        int ch = nw.h - t - 2 * b;
        if (cw != w->surf.w || ch != w->surf.h)
            (void)udwm_resize_client(w, cw, ch);
    }
    if (w->frame_driven)
        udwin_deliver_resize(w);
    w->dirty_all = true;
    udwm_damage(footprint(w));
    udwm_damage(ud_rect_inset(old, -UDWM_SHADOW_MARGIN));
}

/* ------------------------------------------------------------------ */
/* Сборка кадра (damage-композитинг)                                   */
/* ------------------------------------------------------------------ */

/* Прямоугольник кнопки заголовка по кадру f (kind: 0 close, 1 max, 2 min). */
static ud_rect btn_rectf(ud_rect f, int b, int t, int kind)
{
    int right = f.x + f.w - b;
    int idx = (kind == 0) ? 0 : (kind == 1) ? 1 : 2;
    return ud_rect_make(right - (idx + 1) * BTN_W, f.y + b, BTN_W, t);
}

static ud_rect titlebar_rect(const ud_window_t *w)
{
    ud_rect f = w->frame;
    int b = border_w(w);
    return ud_rect_make(f.x + b, f.y + b, f.w - 2 * b, title_h(w));
}

static bool btn_hit(const ud_window_t *w, int kind, int x, int y)
{
    ud_rect r = btn_rectf(w->frame, border_w(w), title_h(w), kind);
    return r.w > 0 && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

/* Глифы кнопок Windows 10: линия, квадрат, крест. */
static void draw_btn_glyph(ud_painter_t *p, ud_rect r, int kind, ud_color c)
{
    int cx = r.x + r.w / 2;
    int cy = r.y + r.h / 2;
    if (kind == 2) {
        ud_fill_rect(p, ud_rect_make(cx - 5, cy, 10, 1), c);
    } else if (kind == 1) {
        ud_fill_rect(p, ud_rect_make(cx - 5, cy - 5, 10, 2), c);
        ud_fill_rect(p, ud_rect_make(cx - 5, cy - 3, 1, 8), c);
        ud_fill_rect(p, ud_rect_make(cx + 4, cy - 3, 1, 8), c);
        ud_fill_rect(p, ud_rect_make(cx - 5, cy + 4, 10, 1), c);
    } else {
        int i;
        for (i = -4; i <= 3; i++) {
            ud_fill_rect(p, ud_rect_make(cx + i, cy + i, 2, 2), c);
            ud_fill_rect(p, ud_rect_make(cx + i, cy - i - 1, 2, 2), c);
        }
    }
}

static void wallpaper_paint(ud_painter_t *p)
{
    ud_rect full = ud_rect_make(0, 0, g_wm.scr_w, g_wm.scr_h);
    ud_fill_gradient_v(p, full, COL_WALL_TOP, COL_WALL_BOT);
}

static void blit_client(ud_painter_t *p, ud_window_t *w, ud_rect origin_frame)
{
    ud_rect cr = udwm_client_rect(w);
    /* origin_frame - кадр как он виден сейчас (со сдвигом анимации). */
    int ox = origin_frame.x + (cr.x - w->frame.x);
    int oy = origin_frame.y + (cr.y - w->frame.y);
    uint32_t save = p->alpha;
    p->alpha = save * w->opacity / 255u;
    if ((w->flags & UDWF_DECOR) || UDWM_RADIUS <= 0) {
        ud_blit(p, &w->surf, ox, oy);
    } else {
        /* Без декора углы клиентской поверхности скруглены вместе с окном:
           по строкам угловых полос понижаем альфу по coverage. */
        int y;
        for (y = 0; y < w->surf.h; y++) {
            if (y < UDWM_RADIUS || y >= w->surf.h - UDWM_RADIUS) {
                int x;
                for (x = 0; x < w->surf.w; x++) {
                    int cov = ud_rounded_cov(x, y, w->surf.w, w->surf.h, UDWM_RADIUS);
                    uint32_t a2;
                    if (cov == 0)
                        continue;
                    a2 = p->alpha * (uint32_t)cov / 255u;
                    {
                        uint32_t keep = p->alpha;
                        ud_painter_t lp;
                        (void)keep;
                        lp = *p;
                        lp.alpha = a2;
                        ud_blit_part(&lp, &w->surf,
                                     ud_rect_make(x, y, 1, 1), ox + x, oy + y);
                    }
                }
            } else {
                ud_blit_part(p, &w->surf,
                             ud_rect_make(0, y, w->surf.w, 1), ox, oy + y);
            }
        }
    }
    p->alpha = save;
}

static void draw_decor(ud_painter_t *p, ud_window_t *w, ud_rect f)
{
    int b = border_w(w);
    int t = title_h(w);
    uint32_t save = p->alpha;
    bool focused = (g_wm.focused == w);
    ud_color title_c = focused ? COL_TITLE_ON : COL_TITLE_OFF;
    ud_color frame_c = focused ? COL_FRAME_ON : COL_FRAME_OFF;
    ud_color text_c = focused ? COL_TEXT_ON : COL_TEXT_OFF;
    p->alpha = save * w->opacity / 255u;
    if ((w->flags & UDWF_DECOR) == 0) {
        p->alpha = save;
        return;
    }
    /* Рамка и светлая полоса заголовка в стиле Windows 10. */
    ud_fill_rect(p, f, frame_c);
    {
        ud_rect bar = ud_rect_make(f.x + b, f.y + b, f.w - 2 * b, t);
        ud_fill_rect(p, bar, title_c);
        /* Заголовок: текст слева от кнопок, обрезанный клипом полосы. */
        if (g_wm.font && w->title[0] && bar.w > 3 * BTN_W + 24) {
            ud_rect clip0 = p->clip;
            ud_rect tc = ud_rect_make(bar.x + 10, bar.y,
                                      bar.w - 10 - 3 * BTN_W, t);
            int base = bar.y + (t - g_wm.font->height) / 2 +
                       g_wm.font->baseline;
            p->clip = rect_intersect(p->clip, tc);
            ud_painter_text(p, bar.x + 10, base, w->title, g_wm.font,
                            text_c, 1);
            p->clip = clip0;
        }
        /* Плоские кнопки справа: залить при наведении, глиф поверх. */
        {
            int kind;
            for (kind = 0; kind < 3; kind++) {
                ud_rect br = btn_rectf(f, b, t, kind);
                bool hov = (g_wm.hover_win == w && g_wm.hover_kind == kind);
                ud_color glyph = text_c;
                if (hov) {
                    if (kind == 0) {
                        ud_fill_rect(p, br, COL_BTN_CLOSE_HOVER);
                        glyph = UD_RGB(255, 255, 255);
                    } else {
                        ud_fill_rect(p, br, COL_BTN_HOVER);
                    }
                }
                draw_btn_glyph(p, br, kind, glyph);
            }
        }
    }
    p->alpha = save;
}

static void draw_warped(ud_painter_t *p, ud_window_t *w)
{
    ud_rect b = w->warp.bounds;
    ud_rect fw = ud_rect_make(0, 0, w->frame.w, w->frame.h);
    int y;
    if (has_shadow(w))
        ud_draw_soft_shadow(p, b, UDWM_RADIUS, 18, 120u * w->opacity / 255u);
    /* Цельный кадр окна (декор: рамка, заголовок, кнопки + клиент) в
     * запасную поверхность: warp деформирует картинку целиком, а не
     * только клиентские внутренности плоскими цветами рамки. Opacity
     * премультипликативно применится внутри draw_decor/blit_client,
     * композит ниже - обычным ud_over. */
    if (w->warp_surf.w != w->frame.w || w->warp_surf.h != w->frame.h) {
        ud_surface_free(&w->warp_surf);
        if (!ud_surface_alloc(&w->warp_surf, w->frame.w, w->frame.h))
            return;
    }
    {
        ud_painter_t tp;
        ud_surface_clear(&w->warp_surf, 0);
        ud_painter_init(&tp, &w->warp_surf);
        tp.alpha = 255;
        draw_decor(&tp, w, fw);
        blit_client(&tp, w, fw);
    }
    for (y = b.y; y < b.y + b.h; y++) {
        ud_warp_row_t row;
        int fr, x, x1;
        const uint32_t *srow;
        uint32_t *drow;
        if (y < p->clip.y || y >= p->clip.y + p->clip.h)
            continue;
        if (y - b.y < 0 || y - b.y >= w->warp.count)
            continue;
        row = w->warp.rows[y - b.y];
        if (row.src < 0 || row.src >= w->warp_surf.h)
            continue;
        fr = row.src;
        x1 = row.x1;
        srow = w->warp_surf.px + (size_t)fr * (size_t)w->warp_surf.stride;
        drow = g_wm.back.px + (size_t)y * (size_t)g_wm.back.stride;
        for (x = row.x0; x < x1; x++) {
            int fc;
            if (x < p->clip.x || x >= p->clip.x + p->clip.w)
                continue;
            if (x < 0 || x >= g_wm.back.w)
                continue;
            fc = (x1 > row.x0) ? (x - row.x0) * w->frame.w / (x1 - row.x0) : 0;
            if (fc < 0 || fc >= w->warp_surf.w)
                continue;
            drow[x] = ud_over(drow[x], srow[fc]);
        }
    }
}

static void draw_window(ud_painter_t *p, ud_window_t *w)
{
    if (w->warping) {
        draw_warped(p, w);
        return;
    }
    {
        ud_rect f = anim_frame(w);
        uint32_t save_alpha = p->alpha;
        if (has_shadow(w)) {
            p->alpha = save_alpha * w->opacity / 255u;
            ud_draw_soft_shadow(p, f, UDWM_RADIUS, 18, 120u);
            p->alpha = save_alpha;
        }
        draw_decor(p, w, f);
        blit_client(p, w, f);
        /* Без декора тело - сама клиентская поверхность (уже нарисована). */
        (void)save_alpha;
    }
}

/* Формы указателя 12x12, как UDW_CUR_* в udwin.h (мост X11 шлёт вид окну). */
static const char *cursor_arrow[12] = {
    "X...........",
    "XX..........",
    "X.X.........",
    "X..X........",
    "X...X.......",
    "X....X......",
    "X.....X.....",
    "X....XXXXX..",
    "X..X........",
    "X.X.X.......",
    "XX..X.......",
    "X....X......"
};
static const char *cursor_text[12] = {
    "XXXXXXXXXXXX",
    ".....XX.....",
    ".....XX.....",
    ".....XX.....",
    ".....XX.....",
    ".....XX.....",
    ".....XX.....",
    ".....XX.....",
    ".....XX.....",
    ".....XX.....",
    ".....XX.....",
    "XXXXXXXXXXXX"
};
static const char *cursor_hand[12] = {
    "....XX......",
    "...XXXX.....",
    "...XXXX.....",
    "...XXXX.X...",
    ".XXXXXXXXX..",
    ".XXXXXXXXX..",
    ".XXXXXXXX...",
    "..XXXXXX....",
    "..XXXX......",
    "...XX.......",
    "............",
    "............"
};
static const char *cursor_ew[12] = {
    "............",
    "............",
    "............",
    "....XXXX....",
    ".X..XXXX..X.",
    "XX..XXXX..XX",
    "XXXXX..XXXXX",
    "XX..XXXX..XX",
    ".X..XXXX..X.",
    "....XXXX....",
    "............",
    "............"
};
static const char *cursor_ns[12] = {
    ".....XX.....",
    "....XXXX....",
    "....XXXX....",
    ".....XX.....",
    "............",
    "XXXXXXXXXXXX",
    "............",
    ".....XX.....",
    "....XXXX....",
    "....XXXX....",
    ".....XX.....",
    "............"
};
static const char *cursor_nwse[12] = {
    "X...........",
    "XX....XX....",
    "X.X...XX....",
    "..XX..XX....",
    "...XXXX.....",
    "....XX......",
    "....XX..XX..",
    "....XX..XX..",
    "...XXXX.X...",
    "..XX....XX..",
    ".XX....XX...",
    "X......XX..."
};
static const char *cursor_nesw[12] = {
    "...........X",
    "....XX....XX",
    "....XX...X.X",
    "....XX..XX..",
    ".....XXXX...",
    "......XX....",
    "..XX..XX....",
    "..XX..XX....",
    "...X.XXXX...",
    "..XX....XX..",
    "...XX....XX.",
    "...XX......X"
};
static const char *cursor_move[12] = {
    ".....XX.....",
    ".....XX.....",
    ".X...XX...X.",
    "..X..XX..X..",
    "...XXXXXX...",
    "XXXXXXXXXXXX",
    "...XXXXXX...",
    "..X..XX..X..",
    ".X...XX...X.",
    ".....XX.....",
    ".....XX.....",
    "............"
};

static const char *const *cursor_shape(uint8_t kind)
{
    switch (kind) {
    case 1: return cursor_text;
    case 2: return cursor_hand;
    case 3: return cursor_ew;
    case 4: return cursor_ns;
    case 5: return cursor_nwse;
    case 6: return cursor_nesw;
    case 7: return cursor_move;
    default: return cursor_arrow;
    }
}

/* Вид указателя: у верхнего окна под курсором (клиентского - его UDW_CUR_*). */
static uint8_t cursor_kind_at(int mx, int my)
{
    int k;
    for (k = g_wm.n - 1; k >= 0; k--) {
        ud_window_t *w = g_wm.order[k];
        ud_rect f;
        if (!shown(w))
            continue;
        f = w->frame;
        if (mx >= f.x && mx < f.x + f.w && my >= f.y && my < f.y + f.h) {
            int e = resize_hit_of(w, mx, my);
            if (e) {
                if ((e & (EDGE_L | EDGE_R)) && (e & (EDGE_T | EDGE_B)))
                    return (e & EDGE_L) ? ((e & EDGE_T) ? 5 : 6)
                                        : ((e & EDGE_T) ? 6 : 5);
                return (e & (EDGE_L | EDGE_R)) ? 3 : 4;
            }
            return w->frame_driven ? w->client_cursor : 0;
        }
    }
    return 0;
}

void udwm_set_client_cursor(ud_window_t *win, uint8_t kind)
{
    if (!win)
        return;
    if (kind > 7)
        kind = 0;
    if (win->client_cursor == kind)
        return;
    win->client_cursor = kind;
    if (g_wm.sw_cursor && g_wm.cursor_rect_valid)
        udwm_damage(g_wm.cursor_rect);
}

static void draw_cursor(ud_painter_t *p)
{
    int cx = g_wm.mx;
    int cy = g_wm.my;
    int x, y;
    const char *const *bits = cursor_shape(cursor_kind_at(cx, cy));
    for (y = 0; y < 12; y++) {
        for (x = 0; x < 12; x++) {
            if (bits[y][x] == 'X') {
                ud_blend_pixel(p, cx + x, cy + y, UD_RGBA(255, 255, 255, 255));
                ud_blend_pixel(p, cx + x + 1, cy + y, UD_RGBA(0, 0, 0, 160));
                ud_blend_pixel(p, cx + x, cy + y + 1, UD_RGBA(0, 0, 0, 160));
            }
        }
    }
}

static ud_rect cursor_rect_at(int mx, int my)
{
    return ud_rect_make(mx, my, 14, 14);
}

static void compose_and_present(void)
{
    int i, n;
    ud_damage_t dmg = g_wm.damage;
    g_wm.damage.count = 0;
    n = dmg.count;
    for (i = 0; i < n; i++) {
        ud_rect d = dmg.rects[i];
        ud_painter_t p;
        int k;
        ud_painter_init(&p, &g_wm.back);
        ud_painter_clip(&p, d);
        wallpaper_paint(&p);
        for (k = 0; k < g_wm.n; k++) {
            ud_window_t *w = g_wm.order[k];
            if (!shown(w))
                continue;
            draw_window(&p, w);
        }
        ud_painter_init(&p, &g_wm.back);
        ud_painter_clip(&p, d);
        if (g_wm.sw_cursor)
            draw_cursor(&p);
        if (g_wm.present)
            g_wm.present(g_wm.present_ctx, &g_wm.back, d);
    }
}

/* ------------------------------------------------------------------ */
/* Перерисовка грязных окон в свои поверхности                          */
/* ------------------------------------------------------------------ */

static void repaint_window(ud_window_t *w)
{
    ud_painter_t p;
    int i;
    if (!w->paint || w->frame_driven || w->dead || !w->visible || !w->surf.px)
        return;
    if (w->dirty_all) {
        ud_painter_init(&p, &w->surf);
        w->paint(w, &p);
        w->dirty_all = false;
        w->ndirty = 0;
        return;
    }
    for (i = 0; i < w->ndirty; i++) {
        ud_rect piece = w->dirty[i];
        ud_painter_init(&p, &w->surf);
        ud_painter_clip(&p, piece);
        w->paint(w, &p);
    }
    w->ndirty = 0;
}

/* ------------------------------------------------------------------ */
/* Ввод                                                                */
/* ------------------------------------------------------------------ */

/* Края окна под курсором (для resize и курсоров): зона захвата шире
 * видимой рамки, углы дают диагональные края. */
static int resize_hit_of(const ud_window_t *w, int x, int y)
{
    ud_rect f;
    int e = 0;
    if (!w || w->maximized || !(w->flags & UDWF_RESIZE))
        return 0;
    f = anim_frame(w);
    if (x < f.x - RESIZE_GRAB || x >= f.x + f.w + RESIZE_GRAB ||
        y < f.y - RESIZE_GRAB || y >= f.y + f.h + RESIZE_GRAB)
        return 0;
    if (x < f.x + RESIZE_GRAB)
        e |= EDGE_L;
    if (x >= f.x + f.w - RESIZE_GRAB)
        e |= EDGE_R;
    if (y < f.y + RESIZE_GRAB)
        e |= EDGE_T;
    if (y >= f.y + f.h - RESIZE_GRAB)
        e |= EDGE_B;
    return e;
}

static ud_window_t *window_at(int x, int y)
{
    int i;
    for (i = g_wm.n - 1; i >= 0; i--) {
        ud_window_t *w = g_wm.order[i];
        ud_rect f;
        if (!shown(w))
            continue;
        f = anim_frame(w);
        if (ud_rect_contains(f, x, y))
            return w;
    }
    return NULL;
}

static void deliver_mouse(ud_window_t *w, ud_mouse_event_t *e)
{
    if (!w)
        return;
    if (w->frame_driven)
        udwin_deliver_mouse(w, e);
    else if (w->on_mouse)
        w->on_mouse(w, e);
}

static void deliver_key(ud_window_t *w, ud_key_event_t *e)
{
    if (!w)
        return;
    if (w->frame_driven) {
        udwin_deliver_key(w, e);
        if (e->down && e->cp >= 32 && e->cp != 127)
            udwin_deliver_text(w, e->cp);
    } else if (w->on_key) {
        (void)w->on_key(w, e);
    }
}

static void handle_motion_to(int x, int y)
{
    ud_window_t *target;
    if (g_wm.sw_cursor && g_wm.cursor_rect_valid)
        udwm_damage(g_wm.cursor_rect);
    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    if (g_wm.scr_w > 0 && x > g_wm.scr_w - 1)
        x = g_wm.scr_w - 1;
    if (g_wm.scr_h > 0 && y > g_wm.scr_h - 1)
        y = g_wm.scr_h - 1;
    g_wm.mx = x;
    g_wm.my = y;
    if (g_wm.sw_cursor) {
        g_wm.cursor_rect = cursor_rect_at(x, y);
        g_wm.cursor_rect_valid = true;
        udwm_damage(g_wm.cursor_rect);
    }
    if (g_wm.resize_win && !g_wm.resize_win->dead) {
        ud_window_t *w = g_wm.resize_win;
        ud_rect f = g_wm.resize_from;
        int b = border_w(w);
        int t = title_h(w);
        int minw = RESIZE_MIN_CW + 2 * b;
        int minh = RESIZE_MIN_CH + t + 2 * b;
        if (g_wm.resize_edges & EDGE_R)
            f.w = g_wm.resize_from.w + (x - g_wm.resize_gx);
        if (g_wm.resize_edges & EDGE_B)
            f.h = g_wm.resize_from.h + (y - g_wm.resize_gy);
        if (g_wm.resize_edges & EDGE_L) {
            int d = x - g_wm.resize_gx;
            f.x = g_wm.resize_from.x + d;
            f.w = g_wm.resize_from.w - d;
        }
        if (g_wm.resize_edges & EDGE_T) {
            int d = y - g_wm.resize_gy;
            f.y = g_wm.resize_from.y + d;
            f.h = g_wm.resize_from.h - d;
        }
        if (f.w < minw) {
            if (g_wm.resize_edges & EDGE_L)
                f.x -= minw - f.w;
            f.w = minw;
        }
        if (f.h < minh) {
            if (g_wm.resize_edges & EDGE_T)
                f.y -= minh - f.h;
            f.h = minh;
        }
        if (f.x != w->frame.x || f.y != w->frame.y ||
            f.w != w->frame.w || f.h != w->frame.h) {
            udwm_damage(footprint(w));
            w->frame.x = f.x;
            w->frame.y = f.y;
            (void)udwm_resize_client(w, f.w - 2 * b, f.h - t - 2 * b);
        }
        return;
    }
    if (g_wm.drag_win && !g_wm.drag_win->dead) {
        ud_window_t *w = g_wm.drag_win;
        ud_rect old = footprint(w);
        w->frame.x = x - g_wm.drag_dx;
        w->frame.y = y - g_wm.drag_dy;
        udwm_damage(old);
        udwm_damage(footprint(w));
        return;
    }
    target = window_at(x, y);
    {
        /* Hover кнопок заголовка: перерисовать полосу при смене. */
        ud_window_t *hw = NULL;
        int hk = -1;
        if (target && (target->flags & UDWF_DECOR)) {
            int k;
            for (k = 0; k < 3; k++) {
                if (btn_hit(target, k, x, y)) {
                    hw = target;
                    hk = k;
                    break;
                }
            }
        }
        if (hw != g_wm.hover_win || hk != g_wm.hover_kind) {
            if (g_wm.hover_win && !g_wm.hover_win->dead)
                udwm_damage(titlebar_rect(g_wm.hover_win));
            g_wm.hover_win = hw;
            g_wm.hover_kind = hk;
            if (hw)
                udwm_damage(titlebar_rect(hw));
        }
    }
    if (target) {
        ud_point_t cp = udwm_to_client(target, x, y);
        ud_mouse_event_t e;
        memset(&e, 0, sizeof(e));
        e.type = UDMOUSE_MOVE;
        e.x = cp.x;
        e.y = cp.y;
        e.buttons = g_wm.buttons;
        e.mods = g_wm.mods;
        deliver_mouse(target, &e);
    }
}

static void handle_button(int button, bool down)
{
    ud_window_t *target;
    ud_point_t cp;
    ud_mouse_event_t e;
    int clicks = 1;
    uint64_t now = udwm_now_ms();

    if (down)
        g_wm.buttons |= button;
    else
        g_wm.buttons &= ~button;

    if (!down) {
        if (g_wm.resize_win && button == UDBTN_LEFT) {
            ud_window_t *rw = g_wm.resize_win;
            g_wm.resize_win = NULL;
            if (!rw->dead && shown(rw)) {
                cp = udwm_to_client(rw, g_wm.mx, g_wm.my);
                memset(&e, 0, sizeof(e));
                e.type = UDMOUSE_UP;
                e.x = cp.x;
                e.y = cp.y;
                e.button = button;
                e.buttons = g_wm.buttons;
                e.mods = g_wm.mods;
                deliver_mouse(rw, &e);
            }
            return;
        }
        target = g_wm.drag_win ? g_wm.drag_win : window_at(g_wm.mx, g_wm.my);
        g_wm.drag_win = NULL;
        if (target && shown(target)) {
            cp = udwm_to_client(target, g_wm.mx, g_wm.my);
            memset(&e, 0, sizeof(e));
            e.type = UDMOUSE_UP;
            e.x = cp.x;
            e.y = cp.y;
            e.button = button;
            e.buttons = g_wm.buttons;
            e.mods = g_wm.mods;
            deliver_mouse(target, &e);
        }
        return;
    }

    target = window_at(g_wm.mx, g_wm.my);
    if (!target)
        return;
    if (!(target->flags & UDWF_NOFOCUS)) {
        if (g_wm.last_down_win == target &&
            now - g_wm.last_down_ms < 400 &&
            g_wm.last_down_x == g_wm.mx && g_wm.last_down_y == g_wm.my)
            clicks = 2;
        udwm_focus(target);
        udwm_raise(target);
    }
    g_wm.last_down_ms = now;
    g_wm.last_down_win = target;
    g_wm.last_down_x = g_wm.mx;
    g_wm.last_down_y = g_wm.my;

    if (button == UDBTN_LEFT && (target->flags & UDWF_RESIZE)) {
        /* Кнопки заголовка главнее края (правый верхний угол - крестик),
           а двойной щелчок по верхней кромке заголовка - maximize. */
        bool on_btn = (target->flags & UDWF_DECOR) &&
                      (btn_hit(target, 0, g_wm.mx, g_wm.my) ||
                       btn_hit(target, 1, g_wm.mx, g_wm.my) ||
                       btn_hit(target, 2, g_wm.mx, g_wm.my));
        int e = on_btn ? 0 : resize_hit_of(target, g_wm.mx, g_wm.my);
        if (e && !(e == EDGE_T && clicks == 2 &&
                   g_wm.my < udwm_client_rect(target).y)) {
            g_wm.resize_win = target;
            g_wm.resize_edges = e;
            g_wm.resize_gx = g_wm.mx;
            g_wm.resize_gy = g_wm.my;
            g_wm.resize_from = target->frame;
            return;
        }
    }

    if ((target->flags & UDWF_DECOR) && button == UDBTN_LEFT) {
        if (btn_hit(target, 0, g_wm.mx, g_wm.my)) {
            udwm_close(target);
            return;
        }
        if (btn_hit(target, 2, g_wm.mx, g_wm.my)) {
            udwm_minimize(target);
            return;
        }
        if (btn_hit(target, 1, g_wm.mx, g_wm.my)) {
            udwm_toggle_maximize(target);
            return;
        }
        {
            ud_rect cr = udwm_client_rect(target);
            if (g_wm.my < cr.y && clicks == 2) {
                udwm_toggle_maximize(target);
                return;
            }
            if (g_wm.my < cr.y) {
                g_wm.drag_win = target;
                g_wm.drag_dx = g_wm.mx - target->frame.x;
                g_wm.drag_dy = g_wm.my - target->frame.y;
            }
        }
    }

    cp = udwm_to_client(target, g_wm.mx, g_wm.my);
    memset(&e, 0, sizeof(e));
    e.type = UDMOUSE_DOWN;
    e.x = cp.x;
    e.y = cp.y;
    e.button = button;
    e.buttons = g_wm.buttons;
    e.clicks = clicks;
    e.mods = g_wm.mods;
    deliver_mouse(target, &e);
}

static void handle_wheel(int clicks)
{
    ud_window_t *target = window_at(g_wm.mx, g_wm.my);
    ud_point_t cp;
    ud_mouse_event_t e;
    if (!target)
        target = g_wm.focused;
    if (!target)
        return;
    cp = udwm_to_client(target, g_wm.mx, g_wm.my);
    memset(&e, 0, sizeof(e));
    e.type = UDMOUSE_WHEEL;
    e.x = cp.x;
    e.y = cp.y;
    e.wheel = clicks;
    e.buttons = g_wm.buttons;
    e.mods = g_wm.mods;
    deliver_mouse(target, &e);
}

static void handle_key_event(uint16_t keycode, uint32_t cp, bool down)
{
    ud_key_event_t e;
    memset(&e, 0, sizeof(e));
    e.cp = cp;
    e.keycode = keycode;
    e.mods = (uint8_t)(g_wm.mods & 0xFFu);
    e.down = down;
    deliver_key(g_wm.focused, &e);
}

void udwm_inject_motion(int x, int y)
{
    handle_motion_to(x, y);
}

void udwm_inject_button(int button, bool down)
{
    handle_button(button, down);
}

void udwm_inject_wheel(int clicks)
{
    handle_wheel(clicks);
}

void udwm_inject_key(uint16_t keycode, uint32_t cp, uint32_t mods, bool down)
{
    ud_key_event_t e;
    memset(&e, 0, sizeof(e));
    e.cp = cp;
    e.keycode = keycode;
    e.mods = (uint8_t)(mods & 0xFFu);
    e.down = down;
    deliver_key(g_wm.focused, &e);
}

#ifndef UDWM_HOST_TEST
static void poll_input(void)
{
    inout_event_t ev;
    while (inout_pop_event(&ev)) {
        if (ev.type == EV_REL) {
            if (ev.code == REL_X)
                handle_motion_to(g_wm.mx + ev.value, g_wm.my);
            else if (ev.code == REL_Y)
                handle_motion_to(g_wm.mx, g_wm.my + ev.value);
            else if (ev.code == REL_WHEEL)
                handle_wheel(ev.value);
        } else if (ev.type == EV_KEY) {
            int button = 0;
            if (ev.code == BTN_LEFT)
                button = UDBTN_LEFT;
            else if (ev.code == BTN_MIDDLE)
                button = UDBTN_MIDDLE;
            else if (ev.code == BTN_RIGHT)
                button = UDBTN_RIGHT;
            if (button) {
                handle_button(button, ev.value != 0);
                continue;
            }
            switch (ev.code) {
            case KEY_LEFTSHIFT:
            case KEY_RIGHTSHIFT:
                if (ev.value)
                    g_wm.mods |= MOD_SHIFT;
                else
                    g_wm.mods &= ~MOD_SHIFT;
                break;
            case KEY_LEFTCTRL:
            case KEY_RIGHTCTRL:
                if (ev.value)
                    g_wm.mods |= MOD_CTRL;
                else
                    g_wm.mods &= ~MOD_CTRL;
                break;
            case KEY_LEFTALT:
            case KEY_RIGHTALT:
                if (ev.value)
                    g_wm.mods |= MOD_ALT;
                else
                    g_wm.mods &= ~MOD_ALT;
                break;
            case KEY_LEFTMETA:
            case KEY_RIGHTMETA:
                if (ev.value) {
                    g_wm.mods |= MOD_META;
                    if (g_wm.meta_hook)
                        g_wm.meta_hook();
                } else {
                    g_wm.mods &= ~MOD_META;
                }
                break;
            default:
                break;
            }
            if (ev.value != 0) {
                char c = inout_keycode_to_ascii(ev.code, inout_get_modifiers());
                handle_key_event(ev.code, c > 0 ? (uint32_t)(uint8_t)c : 0, true);
            } else {
                handle_key_event(ev.code, 0, false);
            }
        }
    }
}
#endif

/* ------------------------------------------------------------------ */
/* Шаг менеджера                                                       */
/* ------------------------------------------------------------------ */

void udwm_step(void)
{
    uint64_t now;
    int i;
    if (g_wm.scr_w <= 0 || !g_wm.back.px)
        return;
#ifndef UDWM_HOST_TEST
    poll_input();
#endif
    now = udwm_now_ms();

    for (i = 0; i < g_wm.n; i++) {
        ud_window_t *w = g_wm.order[i];
        if (w->timer_ms > 0 && !w->dead && now >= w->next_timer && w->on_timer) {
            w->next_timer = now + (uint64_t)w->timer_ms;
            w->on_timer(w);
        }
    }

    tick_animations();
    reap();

    for (i = 0; i < g_wm.n; i++) {
        ud_window_t *w = g_wm.order[i];
        if (w->dead || !w->visible)
            continue;
        if (w->dirty_all || w->ndirty)
            repaint_window(w);
    }

    if (!g_wm.damage.count)
        return;
    /* Не чаще ~250 кадров в секунду: анимациям и так хватает. */
    if (now - g_wm.last_compose_ms < 4 && g_wm.last_compose_ms != 0)
        return;
    g_wm.last_compose_ms = now;
    compose_and_present();
}

/* ------------------------------------------------------------------ */
/* Инициализация                                                       */
/* ------------------------------------------------------------------ */

int udwm_init(int width, int height, ud_present_fn present, void *present_ctx)
{
    if (width <= 0 || height <= 0)
        return -1;
    memset(&g_wm, 0, sizeof(g_wm));
    g_wm.scr_w = width;
    g_wm.scr_h = height;
    g_wm.present = present;
    g_wm.present_ctx = present_ctx;
    g_wm.monitors[0] = ud_rect_make(0, 0, width, height);
    g_wm.nmonitors = 1;
    g_wm.anim.speed_pct = 100;
    g_wm.anim.open_kind = UDOPEN_GLIDE;
    g_wm.anim.min_kind = UDMIN_LAMP;
    g_wm.anim.popup_fade = true;
    g_wm.anim.popup_slide = true;
    g_wm.anim.notify_slide = true;
    g_wm.mx = width / 2;
    g_wm.my = height / 2;
    if (!ud_surface_alloc(&g_wm.back, width, height))
        return -1;
    udwm_damage_all();
    return 0;
}

void udwm_shutdown(void)
{
    udwm_destroy_all();
    ud_surface_free(&g_wm.back);
    memset(&g_wm, 0, sizeof(g_wm));
}

int udwm_screen_w(void) { return g_wm.scr_w; }
int udwm_screen_h(void) { return g_wm.scr_h; }

void udwm_set_monitors(const ud_rect *rects, int n)
{
    int i;
    if (!rects || n <= 0) {
        g_wm.monitors[0] = ud_rect_make(0, 0, g_wm.scr_w, g_wm.scr_h);
        g_wm.nmonitors = 1;
        return;
    }
    if (n > 4)
        n = 4;
    for (i = 0; i < n; i++)
        g_wm.monitors[i] = rects[i];
    g_wm.nmonitors = n;
}

int udwm_monitor_count(void)
{
    return g_wm.nmonitors > 0 ? g_wm.nmonitors : 1;
}

ud_rect udwm_monitor_rect(int i)
{
    if (i < 0 || i >= g_wm.nmonitors)
        return ud_rect_make(0, 0, g_wm.scr_w, g_wm.scr_h);
    return g_wm.monitors[i];
}

ud_rect udwm_monitor_at(int x, int y)
{
    int i;
    for (i = 0; i < g_wm.nmonitors; i++)
        if (ud_rect_contains(g_wm.monitors[i], x, y))
            return g_wm.monitors[i];
    if (g_wm.nmonitors > 0)
        return g_wm.monitors[0];
    return ud_rect_make(0, 0, g_wm.scr_w, g_wm.scr_h);
}

void udwm_set_meta_hook(void (*fn)(void))
{
    g_wm.meta_hook = fn;
}

void udwm_set_anim_config(const ud_anim_config_t *cfg)
{
    if (cfg)
        g_wm.anim = *cfg;
}

void udwm_set_font(const ud_font_t *font)
{
    g_wm.font = font;
}

void udwm_set_minimize_target(ud_min_target_fn fn)
{
    g_wm.min_target = fn;
}

void udwm_set_software_cursor(bool on)
{
    if (g_wm.sw_cursor && !on && g_wm.cursor_rect_valid)
        udwm_damage(g_wm.cursor_rect);
    g_wm.sw_cursor = on;
    if (on) {
        g_wm.cursor_rect = cursor_rect_at(g_wm.mx, g_wm.my);
        g_wm.cursor_rect_valid = true;
        udwm_damage(g_wm.cursor_rect);
    }
}
