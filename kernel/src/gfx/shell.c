/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - оболочка Windows 10: тёмная панель задач, кнопка Пуск
 * с логотипом из четырёх панелей, кнопки запущенных окон, часы справа;
 * меню Пуск - тёмное, слева список программ, справа плитки. Программы
 * лежат в osdata/bin (userprogs/), иконки - gfx/icons.h.
 */
#include <gfx/shell.h>
#include <gfx/wm.h>
#include <gfx/ssfn.h>
#include <gfx/icons.h>
#include <string.h>

#ifndef UDWM_HOST_TEST
#include <elf/elf.h>
#include <process/process.h>
#include <fs/vfs.h>
#include <services/globaltimeservice.h>
#else
#include <stdlib.h>
#endif

#define SHELL_TASKBAR_H 40
#define SHELL_START_W 48
#define SHELL_TASK_W 172
#define SHELL_CLOCK_W 88
#define SHELL_MENU_W 660
#define SHELL_MENU_H 560
#define SHELL_LIST_W 300
#define SHELL_ROW_H 44
#define SHELL_LIST_Y0 64
#define SHELL_TAG_TASKBAR ((void *)(uintptr_t)0x51)
#define SHELL_TAG_MENU ((void *)(uintptr_t)0x52)

/* Цвета Windows 10. */
#define COL_BAR UD_RGB(31, 31, 31)
#define COL_BAR_LINE UD_RGB(52, 52, 52)
#define COL_BTN_HOVER UD_RGB(62, 62, 62)
#define COL_BTN_IDLE UD_RGB(45, 45, 45)
#define COL_ACCENT UD_RGB(0, 120, 215)
#define COL_MENU_BG UD_RGB(32, 32, 32)
#define COL_MENU_LINE UD_RGB(58, 58, 58)
#define COL_MENU_HOVER UD_RGB(62, 62, 62)
#define COL_SEARCH_BG UD_RGB(64, 64, 64)
#define COL_TEXT_DIM UD_RGB(150, 150, 150)

struct shell_prog {
    const char *name;  /* бинарь в /bin */
    const char *title; /* подпись в Пуске */
    const char *icon;  /* имя иконки */
    ud_color tile;     /* цвет плитки */
};

static const struct shell_prog g_progs[] = {
    {"hello", "Приветствие", "hello", UD_RGB(0, 120, 215)},
    {"udsh", "Командная строка", "term", UD_RGB(27, 27, 27)},
    {"cat", "Кот", "cat", UD_RGB(230, 126, 0)},
    {"ls", "Каталог файлов", "ls", UD_RGB(0, 138, 0)},
    {"date", "Дата и время", "date", UD_RGB(162, 0, 255)},
    {"env", "Переменные среды", "env", UD_RGB(0, 130, 140)},
    {"shmtest", "Общая память", "shm", UD_RGB(0, 100, 180)},
    {"socktest", "Сокеты", "sock", UD_RGB(0, 150, 80)},
};
#define SHELL_NPROGS ((int)(sizeof(g_progs) / sizeof(g_progs[0])))

static ud_window_t *g_taskbar;
static ud_window_t *g_menu;
static int g_hover_task; /* -2 старт, >=0 индекс задачи, -1 нет */
static int g_hover_prog; /* >=1000 плитка (индекс-1000), >=0 строка списка, -1 нет */
static ud_window_t *g_focus_at_open;
static char g_last_launched[64];

/* --- утилиты --- */

static void draw_icon(ud_painter_t *p, const char *name, int x, int y)
{
    const ud_icon_t *ic = ud_icon_find(name);
    ud_surface s;
    if (!ic)
        return;
    s.px = (uint32_t *)ic->px;
    s.w = ic->w;
    s.h = ic->h;
    s.stride = ic->w;
    ud_blit_part(p, &s, ud_rect_make(0, 0, ic->w, ic->h), x, y);
}

static const ud_font_t *g_shell_font;

const ud_font_t *udshell_font_ref;

void udshell_set_font(const ud_font_t *font)
{
    g_shell_font = font;
    udshell_font_ref = font;
}

static const ud_font_t *shell_font(void)
{
    return g_shell_font;
}

static int64_t shell_epoch_sec(void)
{
#ifndef UDWM_HOST_TEST
    int64_t ep = time_get_realtime_epoch_sec();
    int32_t off = time_get_timezone_offset();
    if (ep > 0)
        return ep + (int64_t)off * 60;
#endif
    return (int64_t)(udwm_now_ms() / 1000);
}

static void format_hhmm(char buf[8])
{
    int64_t ep = shell_epoch_sec();
    int hh = (int)(ep / 3600) % 24;
    int mm = (int)(ep / 60) % 60;
    if (hh < 0)
        hh += 24;
    if (mm < 0)
        mm += 60;
    buf[0] = (char)('0' + hh / 10);
    buf[1] = (char)('0' + hh % 10);
    buf[2] = ':';
    buf[3] = (char)('0' + mm / 10);
    buf[4] = (char)('0' + mm % 10);
    buf[5] = 0;
}

static void draw_text_left(ud_painter_t *p, int x, int baseline,
                           const char *text, ud_color c)
{
    const ud_font_t *f = shell_font();
    if (f && text && text[0])
        ud_painter_text(p, x, baseline, text, f, c, 1);
}

/* --- панель задач --- */

struct task_collect {
    ud_window_t *wins[32];
    int n;
};

static void collect_task(ud_window_t *w, void *ctx)
{
    struct task_collect *c = (struct task_collect *)ctx;
    if (!w || w->dead)
        return;
    if (w == g_taskbar || w == g_menu)
        return;
    if (w->flags & UDWF_POPUP)
        return;
    if (c->n < 32)
        c->wins[c->n++] = w;
}

static int task_x(int i)
{
    return SHELL_START_W + 6 + i * SHELL_TASK_W;
}

static bool point_in(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static void taskbar_paint(ud_window_t *win, ud_painter_t *p)
{
    int W = win->surf.w;
    int H = win->surf.h;
    struct task_collect c;
    ud_window_t *focused = udwm_focused();
    const ud_font_t *f = shell_font();
    ud_fill_rect(p, ud_rect_make(0, 0, W, H), COL_BAR);
    ud_fill_rect(p, ud_rect_make(0, 0, W, 1), COL_BAR_LINE);
    /* кнопка Пуск */
    {
        ud_rect r = ud_rect_make(0, 0, SHELL_START_W, H);
        if (g_menu)
            ud_fill_rect(p, r, COL_ACCENT);
        else if (g_hover_task == -2)
            ud_fill_rect(p, r, COL_BTN_HOVER);
        /* логотип: четыре панели */
        ud_color logo = UD_RGB(255, 255, 255);
        int lx = 14, ly = 9;
        ud_fill_rect(p, ud_rect_make(lx, ly, 9, 9), logo);
        ud_fill_rect(p, ud_rect_make(lx + 11, ly, 9, 9), logo);
        ud_fill_rect(p, ud_rect_make(lx, ly + 11, 9, 9), logo);
        ud_fill_rect(p, ud_rect_make(lx + 11, ly + 11, 9, 9), logo);
    }
    /* кнопки задач */
    memset(&c, 0, sizeof(c));
    udwm_foreach(collect_task, &c);
    {
        int i;
        for (i = 0; i < c.n; i++) {
            ud_window_t *w = c.wins[i];
            int x = task_x(i);
            int tw = SHELL_TASK_W - 4;
            if (x + tw > W - SHELL_CLOCK_W)
                break;
            if (w == focused)
                ud_fill_rect(p, ud_rect_make(x, 1, tw, H - 1), COL_BTN_HOVER);
            else if (g_hover_task == i)
                ud_fill_rect(p, ud_rect_make(x, 1, tw, H - 1), COL_BTN_HOVER);
            else
                ud_fill_rect(p, ud_rect_make(x, 1, tw, H - 1), COL_BTN_IDLE);
            if (w == focused && !w->minimized)
                ud_fill_rect(p, ud_rect_make(x, H - 3, tw, 3), COL_ACCENT);
            if (f && w->title[0]) {
                ud_rect clip0 = p->clip;
                ud_rect tc = ud_rect_make(x + 46, 0, tw - 52, H);
                /* иконки окон пока нет: первая буква имени - заглушка цвета */
                p->clip = tc;
                {
                    int base = (H + f->baseline - f->height) / 2 -
                               (f->height / 2 - f->baseline / 2);
                    base = H / 2 + f->baseline / 2 - 1;
                    ud_painter_text(p, x + 46, base, w->title, f,
                                    UD_RGB(255, 255, 255), 1);
                }
                p->clip = clip0;
            }
        }
    }
    /* часы */
    if (f) {
        char buf[8];
        int tw2;
        format_hhmm(buf);
        tw2 = ud_font_text_width(f, buf, 1);
        draw_text_left(p, W - SHELL_CLOCK_W + (SHELL_CLOCK_W - tw2) / 2,
                       H / 2 + f->baseline / 2 - 1, buf,
                       UD_RGB(255, 255, 255));
    }
}

static void taskbar_timer(ud_window_t *win)
{
    ud_rect r = ud_rect_make(win->surf.w - SHELL_CLOCK_W, 0,
                             SHELL_CLOCK_W, SHELL_TASKBAR_H);
    udwm_invalidate_rect(win, r);
}

/* --- меню Пуск --- */

static void shell_close_menu(void);

static int tile_pos(int idx, int *x, int *y)
{
    int col = idx % 2;
    int row = idx / 2;
    *x = SHELL_LIST_W + 16 + col * 164;
    *y = 14 + row * 164;
    return 156;
}

static void menu_paint(ud_window_t *win, ud_painter_t *p)
{
    int W = win->surf.w;
    int H = win->surf.h;
    const ud_font_t *f = shell_font();
    int i;
    ud_fill_rect(p, ud_rect_make(0, 0, W, H), COL_MENU_BG);
    ud_fill_rect(p, ud_rect_make(SHELL_LIST_W, 0, 1, H), COL_MENU_LINE);
    /* поисковая строка */
    ud_fill_rect(p, ud_rect_make(12, 14, SHELL_LIST_W - 24, 34),
                 COL_SEARCH_BG);
    if (f)
        draw_text_left(p, 24,
                       14 + (34 - f->height) / 2 + f->baseline,
                       "Поиск", COL_TEXT_DIM);
    /* список программ слева */
    for (i = 0; i < SHELL_NPROGS; i++) {
        int y = SHELL_LIST_Y0 + i * SHELL_ROW_H;
        if (y + SHELL_ROW_H > H - 56)
            break;
        if (g_hover_prog == i)
            ud_fill_rect(p, ud_rect_make(0, y, SHELL_LIST_W, SHELL_ROW_H),
                         COL_MENU_HOVER);
        draw_icon(p, g_progs[i].icon, 12, y + 6);
        if (f)
            draw_text_left(p, 54,
                           y + SHELL_ROW_H / 2 + f->baseline / 2 - 1,
                           g_progs[i].title, UD_RGB(255, 255, 255));
    }
    /* плитки справа */
    for (i = 0; i < SHELL_NPROGS && i < 6; i++) {
        int x, y, sz = tile_pos(i, &x, &y);
        if (y + sz > H - 8)
            break;
        ud_fill_rect(p, ud_rect_make(x, y, sz, sz), g_progs[i].tile);
        if (g_hover_prog == 1000 + i) {
            ud_fill_rect(p, ud_rect_make(x, y, sz, 2), UD_RGB(255, 255, 255));
            ud_fill_rect(p, ud_rect_make(x, y + sz - 2, sz, 2),
                         UD_RGB(255, 255, 255));
            ud_fill_rect(p, ud_rect_make(x, y, 2, sz), UD_RGB(255, 255, 255));
            ud_fill_rect(p, ud_rect_make(x + sz - 2, y, 2, sz),
                         UD_RGB(255, 255, 255));
        }
        draw_icon(p, g_progs[i].icon, x + 12, y + 12);
        if (f)
            draw_text_left(p, x + 12, y + sz - 12, g_progs[i].title,
                           UD_RGB(255, 255, 255));
    }
    /* низ списка: пользователь и питание */
    {
        int cy = H - 28;
        draw_icon(p, "gear", SHELL_LIST_W - 96, cy - 16);
        ud_fill_circle(p, 36, cy - 6, 7, UD_RGB(200, 200, 200));
        ud_fill_circle(p, 36, cy + 10, 10, UD_RGB(200, 200, 200));
        if (f)
            draw_text_left(p, 54, cy + 5, "Пользователь",
                           UD_RGB(255, 255, 255));
        /* значок питания: кольцо + вертикальная черта */
        {
            int px = SHELL_LIST_W - 48;
            int py = cy;
            /* целочисленная окружность радиуса 10, разрыв сверху */
            int cx, cy2, err = 20;
            int x = 10, y = 0;
            ud_color wc = UD_RGB(255, 255, 255);
            while (x >= y) {
                const int pts0[8] = {x, y, y, x, -x, y, -y, x};
                const int pts1[8] = {y, x, x, -y, -y, -x, -x, -y};
                int k;
                for (k = 0; k < 8; k++) {
                    cy2 = py + pts1[k];
                    if (cy2 < py - 8)
                        continue;
                    cx = px + pts0[k];
                    ud_fill_rect(p, ud_rect_make(cx, cy2, 2, 2), wc);
                }
                y++;
                err -= (3 * y) & 1 ? 0 : 0;
                if (err <= 0) {
                    /* корректировка радиуса приблизительная */
                }
                x = 10 - (y * y) / 28;
                if (x < y)
                    break;
            }
            ud_fill_rect(p, ud_rect_make(px - 1, py - 12, 2, 10), wc);
        }
    }
}

static void shell_launch(const char *prog)
{
    size_t n = strlen(prog);
    if (n >= sizeof(g_last_launched))
        n = sizeof(g_last_launched) - 1;
    memcpy(g_last_launched, prog, n);
    g_last_launched[n] = 0;
#ifndef UDWM_HOST_TEST
    struct process *pr = process_create(NULL);
    char pathbuf[160];
    char *argv[2];
    char *envp[2];
    int r;
    if (!pr)
        return;
    process_setup_stdio(pr);
    pr->cwd[0] = '/';
    pr->cwd[1] = 0;
    strcpy(pathbuf, "/bin/");
    strcat(pathbuf, prog);
    /* пробуем /bin, иначе /osdata/bin (ESP может лежать в корне ФС или
       примонтированным под /osdata) */
    {
        int fd = vfs_open(pathbuf, 0 /* O_RDONLY */, 0);
        if (fd >= 0)
            vfs_close(fd);
        else {
            strcpy(pathbuf, "/osdata/bin/");
            strcat(pathbuf, prog);
        }
    }
    argv[0] = (char *)prog;
    argv[1] = NULL;
    envp[0] = "PATH=/bin:/osdata/bin";
    envp[1] = NULL;
    r = elf_exec(pr, pathbuf, argv, envp);
    if (r != 0)
        process_exit(pr, 127);
#endif
}

static void menu_click_at(int x, int y)
{
    int i;
    for (i = 0; i < SHELL_NPROGS; i++) {
        int ry = SHELL_LIST_Y0 + i * SHELL_ROW_H;
        if (point_in(x, y, 0, ry, SHELL_LIST_W, SHELL_ROW_H)) {
            shell_close_menu();
            shell_launch(g_progs[i].name);
            return;
        }
    }
    for (i = 0; i < SHELL_NPROGS && i < 6; i++) {
        int tx, ty, sz = tile_pos(i, &tx, &ty);
        if (point_in(x, y, tx, ty, sz, sz)) {
            shell_close_menu();
            shell_launch(g_progs[i].name);
            return;
        }
    }
}

static int menu_hover_at(int x, int y)
{
    int i;
    for (i = 0; i < SHELL_NPROGS; i++) {
        int ry = SHELL_LIST_Y0 + i * SHELL_ROW_H;
        if (point_in(x, y, 0, ry, SHELL_LIST_W, SHELL_ROW_H))
            return i;
    }
    for (i = 0; i < SHELL_NPROGS && i < 6; i++) {
        int tx, ty, sz = tile_pos(i, &tx, &ty);
        if (point_in(x, y, tx, ty, sz, sz))
            return 1000 + i;
    }
    return -1;
}

static void menu_mouse(ud_window_t *win, const ud_mouse_event_t *e)
{
    (void)win;
    if (e->type == UDMOUSE_MOVE) {
        int h = menu_hover_at(e->x, e->y);
        if (h != g_hover_prog) {
            g_hover_prog = h;
            udwm_invalidate(win);
        }
    } else if (e->type == UDMOUSE_DOWN && e->buttons == UDBTN_LEFT) {
        menu_click_at(e->x, e->y);
    }
}

static void menu_timer(ud_window_t *win)
{
    (void)win;
    if (g_menu && udwm_focused() != g_focus_at_open)
        shell_close_menu();
}

static void shell_open_menu(void)
{
    int W = udwm_screen_w();
    int H = udwm_screen_h();
    int mw = SHELL_MENU_W < W ? SHELL_MENU_W : W;
    int mh = SHELL_MENU_H < H - SHELL_TASKBAR_H ? SHELL_MENU_H
                                                : H - SHELL_TASKBAR_H;
    ud_window_t *m;
    if (g_menu || W <= 0 || H <= 0)
        return;
    m = udwm_create("", mw, mh,
                    UDWF_POPUP | UDWF_NOFOCUS | UDWF_TOPMOST);
    if (!m)
        return;
    m->paint = menu_paint;
    m->on_mouse = menu_mouse;
    m->on_timer = menu_timer;
    m->timer_ms = 120;
    m->user = SHELL_TAG_MENU;
    udwm_set_frame(m, ud_rect_make(0, H - SHELL_TASKBAR_H - mh, mw, mh));
    udwm_add(m, false);
    g_menu = m;
    g_hover_prog = -1;
    g_focus_at_open = udwm_focused();
    if (g_taskbar)
        udwm_invalidate(g_taskbar);
}

static void shell_close_menu(void)
{
    if (!g_menu)
        return;
    udwm_destroy(g_menu);
    g_menu = NULL;
    g_hover_prog = -1;
    if (g_taskbar)
        udwm_invalidate(g_taskbar);
}

/* --- обработчики панели --- */

static void taskbar_mouse(ud_window_t *win, const ud_mouse_event_t *e)
{
    struct task_collect c;
    memset(&c, 0, sizeof(c));
    if (e->type == UDMOUSE_MOVE) {
        int h = -1;
        int i;
        udwm_foreach(collect_task, &c);
        if (point_in(e->x, e->y, 0, 0, SHELL_START_W, SHELL_TASKBAR_H))
            h = -2;
        else {
            for (i = 0; i < c.n; i++) {
                if (point_in(e->x, e->y, task_x(i), 0, SHELL_TASK_W - 4,
                             SHELL_TASKBAR_H)) {
                    h = i;
                    break;
                }
            }
        }
        if (h != g_hover_task) {
            g_hover_task = h;
            udwm_invalidate(win);
        }
        return;
    }
    if (e->type == UDMOUSE_DOWN && e->buttons == UDBTN_LEFT) {
        if (point_in(e->x, e->y, 0, 0, SHELL_START_W, SHELL_TASKBAR_H)) {
            if (g_menu)
                shell_close_menu();
            else
                shell_open_menu();
            return;
        }
        udwm_foreach(collect_task, &c);
        {
            int i;
            for (i = 0; i < c.n; i++) {
                if (point_in(e->x, e->y, task_x(i), 0, SHELL_TASK_W - 4,
                             SHELL_TASKBAR_H)) {
                    ud_window_t *w = c.wins[i];
                    shell_close_menu();
                    if (w->minimized)
                        udwm_restore(w);
                    udwm_focus(w);
                    udwm_raise(w);
                    return;
                }
            }
        }
    }
}

/* --- публичное API --- */

void udshell_attach(void)
{
    int W = udwm_screen_w();
    int H = udwm_screen_h();
    ud_window_t *tb;
    if (W < 240 || H < 160)
        return;
    g_taskbar = NULL;
    g_menu = NULL;
    g_hover_task = -1;
    g_hover_prog = -1;
    tb = udwm_create("", W, SHELL_TASKBAR_H,
                     UDWF_TOPMOST | UDWF_NOFOCUS);
    if (!tb)
        return;
    tb->paint = taskbar_paint;
    tb->on_mouse = taskbar_mouse;
    tb->on_timer = taskbar_timer;
    tb->timer_ms = 250;
    tb->user = SHELL_TAG_TASKBAR;
    udwm_set_frame(tb, ud_rect_make(0, H - SHELL_TASKBAR_H, W,
                                    SHELL_TASKBAR_H));
    udwm_add(tb, false);
    g_taskbar = tb;
}

void udshell_detach(void)
{
    if (g_menu) {
        udwm_destroy(g_menu);
        g_menu = NULL;
    }
    if (g_taskbar) {
        udwm_destroy(g_taskbar);
        g_taskbar = NULL;
    }
}

const char *udshell_last_launched(void)
{
    return g_last_launched;
}
