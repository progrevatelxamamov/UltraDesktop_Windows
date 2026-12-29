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

/* Список программ меню: встроенные (g_progs) + найденные сканированием
 * /bin, /usr/bin (и osdata-вариантов) при старте оболочки. */
#define SHELL_MAX_PROGS 64

struct shell_prog_entry {
    const char *name;
    const char *title;
    const char *icon;
    ud_color tile;
    const char *dir; /* каталог, где нашёлся бинарь (NULL - пробовать все) */
};

static struct shell_prog_entry g_prog_list[SHELL_MAX_PROGS];
static int g_n_prog_list;
static bool g_progs_scanned;
static char g_disc_names[SHELL_MAX_PROGS][64];
static char g_disc_dirs[SHELL_MAX_PROGS][24];

static void shell_scan_progs(void);

static void shell_prog_add(const char *name, const char *title,
                           const char *icon, ud_color tile, const char *dir)
{
    int i;
    if (g_n_prog_list >= SHELL_MAX_PROGS)
        return;
    for (i = 0; i < g_n_prog_list; i++)
        if (!strcmp(g_prog_list[i].name, name))
            return;
    g_prog_list[g_n_prog_list].name = name;
    g_prog_list[g_n_prog_list].title = title;
    g_prog_list[g_n_prog_list].icon = icon;
    g_prog_list[g_n_prog_list].tile = tile;
    g_prog_list[g_n_prog_list].dir = dir;
    g_n_prog_list++;
}

#ifndef UDWM_HOST_TEST
struct shell_scan_ctx {
    const char *dir;
};

static int shell_scan_dir_cb(void *ctx, const char *name,
                             unsigned int name_len, vfs_ino_t ino,
                             uint32_t type, uint64_t pos)
{
    struct shell_scan_ctx *sc = (struct shell_scan_ctx *)ctx;
    static const ud_color cols[] = {
        UD_RGB(0, 120, 215), UD_RGB(0, 138, 0), UD_RGB(230, 126, 0),
        UD_RGB(162, 0, 255), UD_RGB(0, 130, 140), UD_RGB(0, 100, 180),
        UD_RGB(0, 150, 80), UD_RGB(27, 27, 27),
    };
    char buf[64];
    (void)ino;
    (void)pos;
    if (type == DT_DIR)
        return 0;
    if (name_len == 0 || name_len >= sizeof(buf))
        return 0;
    memcpy(buf, name, name_len);
    buf[name_len] = 0;
    if (!strcmp(buf, ".") || !strcmp(buf, ".."))
        return 0;
    if (g_n_prog_list >= SHELL_MAX_PROGS)
        return 0;
    strcpy(g_disc_names[g_n_prog_list], buf);
    strcpy(g_disc_dirs[g_n_prog_list], sc->dir);
    shell_prog_add(g_disc_names[g_n_prog_list], g_disc_names[g_n_prog_list],
                   "", cols[g_n_prog_list % 8],
                   g_disc_dirs[g_n_prog_list]);
    return 0;
}
#endif

static void shell_scan_progs(void)
{
    int i;
    if (g_n_prog_list == 0) {
        for (i = 0; i < g_n_prog_list; i++)
            shell_prog_add(g_progs[i].name, g_progs[i].title, g_progs[i].icon,
                           g_progs[i].tile, NULL);
    }
    if (g_progs_scanned)
        return;
#ifndef UDWM_HOST_TEST
    {
        static const char *dirs[] = {"/bin", "/usr/bin", "/osdata/bin",
                                     "/osdata/usr/bin"};
        int d;
        bool opened_any = false;
        for (d = 0; d < 4; d++) {
            int fd = vfs_open(dirs[d], O_RDONLY | O_DIRECTORY, 0);
            struct shell_scan_ctx sc;
            if (fd < 0)
                continue;
            opened_any = true;
            sc.dir = dirs[d];
            vfs_iterate(fd, &sc, shell_scan_dir_cb);
            vfs_close(fd);
        }
        /* ФС ещё не готова - попробуем ещё раз при следующем открытии Пуска. */
        if (opened_any)
            g_progs_scanned = true;
    }
#else
    g_progs_scanned = true;
#endif
}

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

/* --- кнопка Пуск в стиле Windows 7: стеклянная сфера с флагом --- */

static int shell_isqrt(int v)
{
    int r = 0;
    while ((r + 1) * (r + 1) <= v)
        r++;
    return r;
}

static ud_color orb_lerp(ud_color a, ud_color b, int t255)
{
    int r = (int)(((a >> 16) & 0xFF) + (((b >> 16) & 0xFF) - ((a >> 16) & 0xFF)) * t255 / 255);
    int g = (int)(((a >> 8) & 0xFF) + (((b >> 8) & 0xFF) - ((a >> 8) & 0xFF)) * t255 / 255);
    int bl = (int)(((a >> 0) & 0xFF) + (((b >> 0) & 0xFF) - ((a >> 0) & 0xFF)) * t255 / 255);
    return UD_RGB(r, g, bl);
}

/* Заливка четырёхточечного полигона по скан-линиям (панели флага). */
static void orb_fill_quad(ud_painter_t *p, int x0, int y0, int x1, int y1,
                          int x2, int y2, int x3, int y3, ud_color c)
{
    int ex[4] = {x0, x1, x2, x3};
    int ey[4] = {y0, y1, y2, y3};
    int ymin = y0, ymax = y0, y, e;
    for (e = 1; e < 4; e++) {
        if (ey[e] < ymin) ymin = ey[e];
        if (ey[e] > ymax) ymax = ey[e];
    }
    for (y = ymin; y <= ymax; y++) {
        int xs[2];
        int n = 0;
        for (e = 0; e < 4; e++) {
            int xa = ex[e], ya = ey[e], xb = ex[(e + 1) & 3], yb = ey[(e + 1) & 3];
            int lo, hi;
            if (ya == yb)
                continue;
            lo = ya < yb ? ya : yb;
            hi = ya < yb ? yb : ya;
            if (y < lo || y >= hi)
                continue;
            xs[n++] = xa + (xb - xa) * (y - ya) / (yb - ya);
            if (n == 2)
                break;
        }
        if (n == 2) {
            int xa = xs[0] < xs[1] ? xs[0] : xs[1];
            int xb = xs[0] < xs[1] ? xs[1] : xs[0];
            ud_fill_rect(p, ud_rect_make(xa, y, xb - xa + 1, 1), c);
        }
    }
}

static void draw_start_orb(ud_painter_t *p, int cx, int cy, int r,
                           bool hover, bool open)
{
    int y, x;
    ud_color top = (hover || open) ? UD_RGB(120, 190, 255) : UD_RGB(70, 150, 235);
    ud_color bot = UD_RGB(10, 70, 140);
    if (r < 8)
        r = 8;
    if (hover && !open)
        ud_fill_circle(p, cx, cy, r + 3, UD_RGBA(90, 180, 255, 80));
    /* сфера: вертикальный градиент */
    for (y = -r; y <= r; y++) {
        int dx = shell_isqrt(r * r - y * y);
        int t = (y + r) * 255 / (2 * r);
        ud_fill_rect(p, ud_rect_make(cx - dx, cy + y, 2 * dx + 1, 1),
                     orb_lerp(top, bot, t));
    }
    /* флаг: четыре панели с волной и перспективой */
    {
        int fw = r * 8 / 9, fh = r * 7 / 9;
        int x0 = cx - fw / 2, x1 = x0 + fw;
        int y0 = cy - fh / 2, y1 = y0 + fh;
        int mx = x0 + fw / 2, my = y0 + fh / 2;
        orb_fill_quad(p, x0 + 1, y0 + 2, mx - 1, y0, mx - 1, my, x0 + 1, my + 1,
                      UD_RGB(245, 80, 60));
        orb_fill_quad(p, mx + 1, y0, x1, y0 + 1, x1, my - 1, mx + 1, my,
                      UD_RGB(90, 200, 90));
        orb_fill_quad(p, x0 + 1, my + 2, mx - 1, my + 1, mx - 1, y1, x0, y1 - 2,
                      UD_RGB(60, 140, 245));
        orb_fill_quad(p, mx + 1, my + 1, x1, my, x1, y1 - 1, mx + 1, y1,
                      UD_RGB(250, 200, 60));
    }
    /* стеклянный блик сверху и тёмная кайма */
    {
        int rx = r * 62 / 100, ry = r * 42 / 100;
        int ey0 = cy - r * 42 / 100;
        for (y = ey0 - ry; y <= ey0 + ry; y++) {
            for (x = cx - rx; x <= cx + rx; x++) {
                int ddx = x - cx, ddy = y - ey0;
                int e2 = ddx * ddx * ry * ry + ddy * ddy * rx * rx;
                int lim = rx * rx * ry * ry;
                if (e2 < lim) {
                    int a = 90 - (90 * e2) / (lim ? lim : 1);
                    if (a > 0)
                        ud_blend_pixel(p, x, y, UD_RGBA(255, 255, 255, (uint32_t)a));
                }
            }
        }
        for (y = cy - r; y <= cy + r; y++) {
            for (x = cx - r; x <= cx + r; x++) {
                int ddx = x - cx, ddy = y - cy;
                int d2 = ddx * ddx + ddy * ddy;
                if (d2 > (r - 1) * (r - 1) && d2 <= r * r)
                    ud_blend_pixel(p, x, y, UD_RGBA(0, 20, 50, 110));
            }
        }
    }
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
        if (g_hover_task == -2 && !g_menu)
            ud_fill_rect(p, r, COL_BTN_HOVER);
        draw_start_orb(p, SHELL_START_W / 2, H / 2, H / 2 - 2,
                       g_hover_task == -2, g_menu != NULL);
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
    for (i = 0; i < g_n_prog_list; i++) {
        int y = SHELL_LIST_Y0 + i * SHELL_ROW_H;
        if (y + SHELL_ROW_H > H - 56)
            break;
        if (g_hover_prog == i)
            ud_fill_rect(p, ud_rect_make(0, y, SHELL_LIST_W, SHELL_ROW_H),
                         COL_MENU_HOVER);
        draw_icon(p, g_prog_list[i].icon, 12, y + 6);
        if (f)
            draw_text_left(p, 54,
                           y + SHELL_ROW_H / 2 + f->baseline / 2 - 1,
                           g_prog_list[i].title, UD_RGB(255, 255, 255));
    }
    /* плитки справа */
    for (i = 0; i < g_n_prog_list && i < 6; i++) {
        int x, y, sz = tile_pos(i, &x, &y);
        if (y + sz > H - 8)
            break;
        ud_fill_rect(p, ud_rect_make(x, y, sz, sz), g_prog_list[i].tile);
        if (g_hover_prog == 1000 + i) {
            ud_fill_rect(p, ud_rect_make(x, y, sz, 2), UD_RGB(255, 255, 255));
            ud_fill_rect(p, ud_rect_make(x, y + sz - 2, sz, 2),
                         UD_RGB(255, 255, 255));
            ud_fill_rect(p, ud_rect_make(x, y, 2, sz), UD_RGB(255, 255, 255));
            ud_fill_rect(p, ud_rect_make(x + sz - 2, y, 2, sz),
                         UD_RGB(255, 255, 255));
        }
        draw_icon(p, g_prog_list[i].icon, x + 12, y + 12);
        if (f)
            draw_text_left(p, x + 12, y + sz - 12, g_prog_list[i].title,
                           UD_RGB(255, 255, 255));
    }
    /* низ списка: пользователь и питание */
    {
        int cy = H - 28;
        draw_icon(p, "gear", SHELL_LIST_W - 96, cy - 16);
        if (udgfx_mirror())
            ud_fill_rect(p, ud_rect_make(SHELL_LIST_W - 72, cy - 24, 8, 8),
                         COL_ACCENT);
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

static void shell_launch(const char *prog, const char *hint_dir)
{
    size_t n = strlen(prog);
    if (n >= sizeof(g_last_launched))
        n = sizeof(g_last_launched) - 1;
    memcpy(g_last_launched, prog, n);
    g_last_launched[n] = 0;
#ifndef UDWM_HOST_TEST
    struct process *pr = process_create(NULL);
    char pathbuf[160];
    char chosen[160];
    const char *dirs[5];
    int nd = 0, di, r;
    char *argv[2];
    char *envp[2];
    if (!pr)
        return;
    process_setup_stdio(pr);
    pr->cwd[0] = '/';
    pr->cwd[1] = 0;
    if (hint_dir && hint_dir[0])
        dirs[nd++] = hint_dir;
    dirs[nd++] = "/bin";
    dirs[nd++] = "/usr/bin";
    dirs[nd++] = "/osdata/bin";
    dirs[nd++] = "/osdata/usr/bin";
    chosen[0] = 0;
    for (di = 0; di < nd; di++) {
        int fd;
        strcpy(pathbuf, dirs[di]);
        strcat(pathbuf, "/");
        strcat(pathbuf, prog);
        fd = vfs_open(pathbuf, 0 /* O_RDONLY */, 0);
        if (fd >= 0) {
            vfs_close(fd);
            strcpy(chosen, pathbuf);
            break;
        }
    }
    if (!chosen[0]) {
        strcpy(chosen, dirs[0]);
        strcat(chosen, "/");
        strcat(chosen, prog);
    }
    argv[0] = (char *)prog;
    argv[1] = NULL;
    envp[0] = "PATH=/bin:/usr/bin:/osdata/bin:/osdata/usr/bin";
    envp[1] = NULL;
    r = elf_exec(pr, chosen, argv, envp);
    if (r != 0)
        process_exit(pr, 127);
#endif
}

static void menu_click_at(int x, int y)
{
    int i;
    /* шестерёнка внизу списка: дублирование экранов вкл/выкл */
    if (g_menu && point_in(x, y, SHELL_LIST_W - 108, g_menu->surf.h - 64, 56, 48)) {
        udgfx_set_mirror(!udgfx_mirror());
        udwm_damage_all();
        udwm_invalidate(g_menu);
        return;
    }
    for (i = 0; i < g_n_prog_list; i++) {
        int ry = SHELL_LIST_Y0 + i * SHELL_ROW_H;
        if (point_in(x, y, 0, ry, SHELL_LIST_W, SHELL_ROW_H)) {
            shell_close_menu();
            shell_launch(g_prog_list[i].name, g_prog_list[i].dir);
            return;
        }
    }
    for (i = 0; i < g_n_prog_list && i < 6; i++) {
        int tx, ty, sz = tile_pos(i, &tx, &ty);
        if (point_in(x, y, tx, ty, sz, sz)) {
            shell_close_menu();
            shell_launch(g_prog_list[i].name, g_prog_list[i].dir);
            return;
        }
    }
}

static int menu_hover_at(int x, int y)
{
    int i;
    for (i = 0; i < g_n_prog_list; i++) {
        int ry = SHELL_LIST_Y0 + i * SHELL_ROW_H;
        if (point_in(x, y, 0, ry, SHELL_LIST_W, SHELL_ROW_H))
            return i;
    }
    for (i = 0; i < g_n_prog_list && i < 6; i++) {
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
    shell_scan_progs();
    m = udwm_create("", mw, mh,
                    UDWF_POPUP | UDWF_NOFOCUS | UDWF_TOPMOST);
    if (!m)
        return;
    m->paint = menu_paint;
    m->on_mouse = menu_mouse;
    m->on_timer = menu_timer;
    m->timer_ms = 120;
    m->user = SHELL_TAG_MENU;
    {
        int ty = g_taskbar ? g_taskbar->frame.y : (H - SHELL_TASKBAR_H);
        udwm_set_frame(m, ud_rect_make(0, ty - mh, mw, mh));
    }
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

static void shell_meta_toggle(void)
{
    if (g_menu)
        shell_close_menu();
    else
        shell_open_menu();
}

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
    shell_scan_progs();
    udwm_set_meta_hook(shell_meta_toggle); /* клавиша Win открывает Пуск */
    tb = udwm_create("", W, SHELL_TASKBAR_H,
                     UDWF_TOPMOST | UDWF_NOFOCUS);
    if (!tb)
        return;
    tb->paint = taskbar_paint;
    tb->on_mouse = taskbar_mouse;
    tb->on_timer = taskbar_timer;
    tb->timer_ms = 250;
    tb->user = SHELL_TAG_TASKBAR;
    {
        /* панель тянется через весь виртуальный стол, но стоит на низу
         * основного монитора (не самого высокого из подключённых) */
        int prim_h = udwm_monitor_at(0, 0).h;
        if (prim_h <= 0 || prim_h > H)
            prim_h = H;
        udwm_set_frame(tb, ud_rect_make(0, prim_h - SHELL_TASKBAR_H, W,
                                        SHELL_TASKBAR_H));
    }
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
