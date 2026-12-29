/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - демо оконного менеджера для kterm: `gfx demo`.
 *
 * Три окна на чистом менеджере, без оболочки: обычное с анимацией
 * открытия, с таймером и частичной перерисовкой, и «программа Linux»
 * (frame-driven: кадры пишутся прямо в поверхность, как из /dev/window).
 * Сворачивание с лампой в воображаемую иконку панели, выход - ESC.
 * Таймаута нет: после разового сценария стадии демо продолжает
 * работать бесконечно, пока не нажмут ESC.
 * Текста пока нет: шрифтового движка в порте ещё нет, заголовки пустые.
 */
#include <gfx/wm.h>
#include <gfx/udwin.h>
#include <string.h>
#include <scheduler/scheduler.h>
#include <services/inoutservice.h>
#include <stb.h>

static bool g_quit;

struct demo_ctx {
    int x, y, vx, vy;
    uint32_t phase;
};

static bool demo_key(ud_window_t *win, const ud_key_event_t *e)
{
    (void)win;
    if (e->down && e->keycode == KEY_ESC)
        g_quit = true;
    return true;
}

/* Окно 1: рисуется целиком каждый раз, когда грязное. */
static void paint_main(ud_window_t *win, ud_painter_t *p)
{
    struct demo_ctx *ctx = (struct demo_ctx *)win->user;
    (void)ctx;
    ud_fill_gradient_v(p, ud_rect_make(0, 0, win->surf.w, win->surf.h),
                       UD_RGB(58, 74, 110), UD_RGB(24, 30, 48));
    ud_fill_rounded(p, ud_rect_make(24, 24, win->surf.w - 48, win->surf.h - 48),
                    18, UD_RGB(230, 233, 240));
    ud_fill_circle(p, win->surf.w / 3, win->surf.h / 2, 34, UD_RGB(205, 84, 84));
    ud_fill_circle(p, win->surf.w / 2 + 40, win->surf.h / 2 - 20, 24, UD_RGB(110, 168, 110));
    ud_fill_circle(p, win->surf.w / 2 + 90, win->surf.h / 2 + 26, 16, UD_RGB(205, 175, 84));
    ud_fill_rect(p, ud_rect_make(24, win->surf.h - 44, win->surf.w - 48, 3),
                 UD_RGB(58, 74, 110));
}

/* Окно 2: шахматка + прыгающий мяч по таймеру, перерисовка кусками. */
static void paint_ball_win(ud_window_t *win, ud_painter_t *p)
{
    struct demo_ctx *ctx = (struct demo_ctx *)win->user;
    int x, y;
    for (y = 0; y < win->surf.h; y += 16) {
        for (x = 0; x < win->surf.w; x += 16) {
            int dark = ((x / 16 + y / 16) & 1) != 0;
            ud_fill_rect(p, ud_rect_make(x, y, 16, 16),
                         dark ? UD_RGB(32, 34, 44) : UD_RGB(226, 228, 236));
        }
    }
    ud_fill_circle(p, ctx->x, ctx->y, 12, UD_RGB(210, 90, 60));
}

static void timer_ball(ud_window_t *win)
{
    struct demo_ctx *ctx = (struct demo_ctx *)win->user;
    int r = 12;
    ud_rect before = ud_rect_make(ctx->x - r - 2, ctx->y - r - 2, 2 * r + 5, 2 * r + 5);
    ctx->x += ctx->vx;
    ctx->y += ctx->vy;
    if (ctx->x < r + 2 || ctx->x > win->surf.w - r - 3)
        ctx->vx = -ctx->vx;
    if (ctx->y < r + 2 || ctx->y > win->surf.h - r - 3)
        ctx->vy = -ctx->vy;
    if (ctx->x < r + 2)
        ctx->x = r + 2;
    if (ctx->x > win->surf.w - r - 3)
        ctx->x = win->surf.w - r - 3;
    if (ctx->y < r + 2)
        ctx->y = r + 2;
    if (ctx->y > win->surf.h - r - 3)
        ctx->y = win->surf.h - r - 3;
    udwm_invalidate_rect(win, before);
    udwm_invalidate_rect(win, ud_rect_make(ctx->x - r - 2, ctx->y - r - 2,
                                           2 * r + 5, 2 * r + 5));
}

/* Окно 3: «программа Linux» - кадры прямо в поверхность по таймеру. */
static void timer_frame_win(ud_window_t *win)
{
    struct demo_ctx *ctx = (struct demo_ctx *)win->user;
    int x, y;
    ctx->phase++;
    for (y = 0; y < win->surf.h; y++) {
        uint32_t *row = win->surf.px + (size_t)y * (size_t)win->surf.stride;
        for (x = 0; x < win->surf.w; x++) {
            int band = ((x + (int)ctx->phase * 2) / 24) & 3;
            ud_color c = band == 0 ? UD_RGB(24, 28, 40)
                       : band == 1 ? UD_RGB(38, 52, 84)
                       : band == 2 ? UD_RGB(52, 70, 110)
                                   : UD_RGB(30, 40, 64);
            row[x] = ud_premul(c);
        }
    }
    /* Бегущий прямоугольник поверх полос. */
    {
        int bx = (int)(ctx->phase * 3u) % (uint32_t)(win->surf.w > 60 ? win->surf.w - 50 : 1);
        int by = win->surf.h / 2 - 16;
        for (y = by; y < by + 32 && y < win->surf.h; y++) {
            uint32_t *row = win->surf.px + (size_t)y * (size_t)win->surf.stride;
            for (x = bx; x < bx + 50 && x < win->surf.w; x++)
                row[x] = ud_premul(UD_RGB(220, 180, 80));
        }
    }
    udwm_invalidate(win);
}

static bool demo_min_target(ud_window_t *win, ud_rect *icon)
{
    (void)win;
    *icon = ud_rect_make(udwm_screen_w() / 2 - 40, udwm_screen_h() - 44, 80, 36);
    return true;
}

void udgfx_demo(void)
{
    static struct demo_ctx ctx_main, ctx_ball, ctx_frame;
    ud_window_t *w_main, *w_ball, *w_frame;
    uint64_t t0;
    int stage = 0;

    if (udgfx_init_from_bootfb() != 0) {
        kprintf(0, "gfx: нет кадра прошивки (нужен bpp=32)\r\n");
        return;
    }
    memset(&ctx_main, 0, sizeof(ctx_main));
    memset(&ctx_ball, 0, sizeof(ctx_ball));
    memset(&ctx_frame, 0, sizeof(ctx_frame));
    ctx_ball.x = 60;
    ctx_ball.y = 50;
    ctx_ball.vx = 3;
    ctx_ball.vy = 2;

    udwm_set_software_cursor(true);
    udwm_set_minimize_target(demo_min_target);
    {
        ud_anim_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.speed_pct = 100;
        cfg.open_kind = UDOPEN_ZOOM;
        cfg.min_kind = UDMIN_LAMP;
        cfg.popup_fade = true;
        cfg.popup_slide = true;
        cfg.notify_slide = true;
        udwm_set_anim_config(&cfg);
    }

    g_quit = false;
    w_main = udwm_create("main", 480, 300, UDWF_NORMAL);
    if (!w_main)
        goto out;
    w_main->paint = paint_main;
    w_main->on_key = demo_key;
    w_main->user = &ctx_main;
    udwm_add(w_main, true);

    w_ball = NULL;
    w_frame = NULL;
    t0 = udwm_now_ms();

    /* Без таймаута: демо живёт, пока не нажмут ESC. Стадии выше -
     * разовый сценарий открытия/минимизации, дальше окна просто
     * продолжают анимироваться по своим таймерам. */
    while (!g_quit) {
        uint64_t el = udwm_now_ms() - t0;
        if (stage == 0 && el > 1500) {
            stage = 1;
            w_ball = udwm_create("ball", 360, 240, UDWF_NORMAL);
            if (w_ball) {
                w_ball->paint = paint_ball_win;
                w_ball->on_key = demo_key;
                w_ball->user = &ctx_ball;
                w_ball->timer_ms = 33;
                w_ball->next_timer = udwm_now_ms() + 33;
                w_ball->on_timer = timer_ball;
                udwm_set_frame(w_ball, ud_rect_make(420, 320, 360 + 4, 240 + 32));
                udwm_add(w_ball, true);
            }
        }
        if (stage == 1 && el > 3000) {
            stage = 2;
            w_frame = udwm_create("linux-app", 420, 260, UDWF_NORMAL);
            if (w_frame) {
                w_frame->frame_driven = true;
                w_frame->on_key = demo_key;
                w_frame->user = &ctx_frame;
                w_frame->timer_ms = 33;
                w_frame->next_timer = udwm_now_ms() + 33;
                w_frame->on_timer = timer_frame_win;
                udwm_set_frame(w_frame, ud_rect_make(120, 380, 420 + 4, 260 + 32));
                udwm_add(w_frame, true);
                timer_frame_win(w_frame);
            }
        }
        if (stage == 2 && el > 10000 && w_ball) {
            stage = 3;
            udwm_minimize(w_ball);
        }
        if (stage == 3 && el > 14000 && w_ball) {
            stage = 4;
            udwm_restore(w_ball);
        }
        if (stage == 4 && el > 20000 && w_main) {
            stage = 5;
            udwm_toggle_maximize(w_main);
        }
        if (stage == 5 && el > 24000 && w_main) {
            stage = 6;
            udwm_toggle_maximize(w_main);
        }
        udwm_step();
        sched_sleep_ms(4);
    }

    if (w_frame)
        udwm_destroy(w_frame);
    if (w_ball)
        udwm_destroy(w_ball);
    if (w_main)
        udwm_destroy(w_main);
out:
    udwm_shutdown();
    udgfx_clear_bootfb();
    kprintf(0, "gfx demo: конец (ESC). Экран очищен.\r\n");
}
