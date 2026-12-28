/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - /dev/window: окна программ Linux.
 *
 * Как lx/window.cpp в ЫвакОС: программа пишет сообщения (см. udwin.h),
 * рабочий стол показывает кадры в своём окне и складывает ввод в очередь
 * событий. Сервера X/Wayland в ядре нет: X11-программы приходят через
 * маленький userspace-мост (свой Xvfb + mmap его буфера), который пишет
 * сюда готовые BGRA-кадры, а события отсюда забирает и скармливает XTest.
 */
#include <gfx/wm.h>
#include <gfx/udwin.h>
#include <string.h>

#ifndef UDWM_HOST_TEST
#include <mm/malloc.h>
#include <fs/vfs.h>
#include <scheduler/scheduler.h>
#include <errno.h>
#else
#include <stdlib.h>
#endif

#define UDW_MAX_EV 256
#define UDW_HDR_MAX 16

struct udw_conn {
    ud_window_t *win;

    /* Разбор потока от программы: тип -> заголовок -> тело. */
    uint8_t hdr[UDW_HDR_MAX];
    int hdr_have;
    int hdr_need;
    uint32_t msg_type;
    uint64_t body_left;

    /* Кадр пишется прямо в поверхность окна, по кускам вызова write. */
    uint32_t fw, fh, fstride;
    uint32_t frow;
    uint32_t fcol; /* байт уже скопировано в текущей строке кадра */

    /* TITLE целиком не обязан влезать в один write. */
    uint32_t tlen;
    uint32_t tgot;
    char tbuf[96];

    /* К программе: очередь событий. */
    struct udw_event ev[UDW_MAX_EV];
    int eh, en;
};

static uint32_t rd32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

struct udw_conn *udwin_conn_create(void)
{
    struct udw_conn *conn = (struct udw_conn *)malloc(sizeof(struct udw_conn));
    if (!conn)
        return NULL;
    memset(conn, 0, sizeof(*conn));
    return conn;
}

bool udwin_conn_pop(struct udw_conn *conn, struct udw_event *out)
{
    if (!conn || conn->en == 0)
        return false;
    *out = conn->ev[conn->eh];
    conn->eh = (conn->eh + 1) % UDW_MAX_EV;
    conn->en--;
    return true;
}

static void conn_push(struct udw_conn *conn, const struct udw_event *e)
{
    int tail;
    if (conn->en >= UDW_MAX_EV)
        return; /* очередь полна: событие теряем, как в ЫвакОС */
    tail = (conn->eh + conn->en) % UDW_MAX_EV;
    conn->ev[tail] = *e;
    conn->en++;
}

static struct udw_conn *conn_of(ud_window_t *win)
{
    if (!win)
        return NULL;
    return (struct udw_conn *)win->client_ctx;
}

static void fill_event_time(struct udw_event *e)
{
    memset(e, 0, sizeof(*e));
    e->time_ms = (uint32_t)udwm_now_ms();
}

/* ------------------------------------------------------------------ */
/* События к программе                                                 */
/* ------------------------------------------------------------------ */

void udwin_deliver_mouse(ud_window_t *win, const ud_mouse_event_t *e)
{
    struct udw_conn *conn = conn_of(win);
    struct udw_event ev;
    if (!conn)
        return;
    fill_event_time(&ev);
    if (e->type == UDMOUSE_MOVE) {
        ev.type = UDW_EV_MOTION;
        ev.x = e->x;
        ev.y = e->y;
    } else if (e->type == UDMOUSE_DOWN || e->type == UDMOUSE_UP) {
        ev.type = UDW_EV_BUTTON;
        ev.x = e->x;
        ev.y = e->y;
        ev.key = e->button == UDBTN_LEFT ? 1 : (e->button == UDBTN_MIDDLE ? 2 : 3);
        ev.pressed = e->type == UDMOUSE_DOWN ? 1 : 0;
    } else if (e->type == UDMOUSE_WHEEL) {
        ev.type = UDW_EV_WHEEL;
        ev.x = e->x;
        ev.y = e->y;
        ev.dy = e->wheel;
    } else {
        return;
    }
    ev.mods = e->mods;
    conn_push(conn, &ev);
}

void udwin_deliver_key(ud_window_t *win, const ud_key_event_t *e)
{
    struct udw_conn *conn = conn_of(win);
    struct udw_event ev;
    if (!conn)
        return;
    fill_event_time(&ev);
    ev.type = UDW_EV_KEY;
    ev.key = e->cp;
    ev.code = e->keycode;
    ev.mods = e->mods;
    ev.pressed = e->down ? 1 : 0;
    conn_push(conn, &ev);
}

void udwin_deliver_text(ud_window_t *win, uint32_t cp)
{
    struct udw_conn *conn = conn_of(win);
    struct udw_event ev;
    if (!conn)
        return;
    fill_event_time(&ev);
    ev.type = UDW_EV_TEXT;
    if (cp < 0x80) {
        ev.text[0] = (char)cp;
        ev.len = 1;
    } else if (cp < 0x800) {
        ev.text[0] = (char)(0xC0 | (cp >> 6));
        ev.text[1] = (char)(0x80 | (cp & 0x3F));
        ev.len = 2;
    } else {
        ev.text[0] = (char)(0xE0 | (cp >> 12));
        ev.text[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        ev.text[2] = (char)(0x80 | (cp & 0x3F));
        ev.len = 3;
    }
    conn_push(conn, &ev);
}

void udwin_deliver_resize(ud_window_t *win)
{
    struct udw_conn *conn = conn_of(win);
    struct udw_event ev;
    if (!conn || !win)
        return;
    fill_event_time(&ev);
    ev.type = UDW_EV_RESIZE;
    ev.x = win->surf.w;
    ev.y = win->surf.h;
    conn_push(conn, &ev);
}

void udwin_deliver_close(ud_window_t *win)
{
    struct udw_conn *conn = conn_of(win);
    struct udw_event ev;
    if (!conn)
        return;
    fill_event_time(&ev);
    ev.type = UDW_EV_CLOSE;
    conn_push(conn, &ev);
}

/* ------------------------------------------------------------------ */
/* Разбор потока от программы                                          */
/* ------------------------------------------------------------------ */

static int header_size_for(uint32_t type)
{
    switch (type) {
    case UDW_OPEN:
    case UDW_FRAME:
        return 16;
    case UDW_TITLE:
    case UDW_CURSOR:
        return 8;
    case UDW_CLOSE:
    case UDW_BLANK:
        return 4;
    default:
        return 0;
    }
}

static void conn_open_window(struct udw_conn *conn, uint32_t w, uint32_t h, uint32_t flags)
{
    if (w == 0 || h == 0 || w > 8192 || h > 8192)
        return;
    if (conn->win) {
        (void)udwm_resize_client(conn->win, (int)w, (int)h);
        return;
    }
    {
        uint32_t wf = (flags & UDW_F_DECOR) ? UDWF_NORMAL : UDWF_POPUP;
        ud_window_t *win;
        if (flags & UDW_F_TOPMOST)
            wf |= UDWF_TOPMOST;
        if (flags & UDW_F_NOSHADOW)
            wf |= UDWF_NOSHADOW;
        win = udwm_create("", (int)w, (int)h, wf);
        if (!win)
            return;
        win->frame_driven = true;
        win->client_ctx = conn;
        conn->win = win;
        udwm_add(win, true);
    }
}

static void conn_finish_title(struct udw_conn *conn)
{
    ud_window_t *win = conn->win;
    uint32_t i, n;
    if (!win)
        return;
    n = conn->tgot;
    if (n > 63)
        n = 63;
    for (i = 0; i < n; i++)
        win->title[i] = conn->tbuf[i];
    win->title[n] = 0;
    udwm_damage(win->frame);
}

static void conn_on_header(struct udw_conn *conn)
{
    uint32_t type = conn->msg_type;
    if (type == UDW_OPEN) {
        uint32_t w = rd32le(conn->hdr + 4);
        uint32_t h = rd32le(conn->hdr + 8);
        uint32_t flags = rd32le(conn->hdr + 12);
        conn->body_left = 0;
        conn_open_window(conn, w, h, flags);
    } else if (type == UDW_FRAME) {
        conn->fw = rd32le(conn->hdr + 4);
        conn->fh = rd32le(conn->hdr + 8);
        conn->fstride = rd32le(conn->hdr + 12);
        conn->frow = 0;
        conn->fcol = 0;
        if (conn->fstride < conn->fw * 4u)
            conn->fstride = conn->fw * 4u;
        conn->body_left = (uint64_t)conn->fstride * conn->fh;
        if (conn->win && (conn->fw != (uint32_t)conn->win->surf.w ||
                          conn->fh != (uint32_t)conn->win->surf.h)) {
            if (conn->fw > 0 && conn->fh > 0 && conn->fw <= 8192 && conn->fh <= 8192)
                (void)udwm_resize_client(conn->win, (int)conn->fw, (int)conn->fh);
        }
    } else if (type == UDW_TITLE) {
        conn->tlen = rd32le(conn->hdr + 4);
        conn->tgot = 0;
        conn->body_left = conn->tlen;
        if (conn->tlen == 0)
            conn_finish_title(conn);
    } else if (type == UDW_CURSOR) {
        conn->body_left = 0;
        if (conn->win)
            udwm_set_client_cursor(conn->win, (uint8_t)rd32le(conn->hdr + 4));
    } else {
        conn->body_left = 0;
    }
}

static void conn_on_body_bytes(struct udw_conn *conn, const uint8_t *p, size_t n)
{
    if (conn->msg_type == UDW_FRAME) {
        ud_window_t *win = conn->win;
        while (n > 0) {
            uint32_t room_row = conn->fstride - conn->fcol;
            uint32_t take = (uint32_t)n;
            if (take > room_row)
                take = room_row;
            if (win && win->surf.px && conn->frow < conn->fh &&
                conn->frow < (uint32_t)win->surf.h) {
                uint32_t dst_room = (conn->fw * 4u > conn->fcol)
                    ? conn->fw * 4u - conn->fcol : 0;
                uint32_t copy = take < dst_room ? take : dst_room;
                if (copy > 0) {
                    uint8_t *dst = (uint8_t *)(win->surf.px +
                        (size_t)conn->frow * (size_t)win->surf.stride);
                    memcpy(dst + conn->fcol, p, copy);
                }
            }
            p += take;
            n -= take;
            conn->fcol += take;
            if (conn->fcol >= conn->fstride) {
                conn->fcol = 0;
                conn->frow++;
            }
        }
        if (conn->body_left == 0 && win)
            udwm_invalidate(win);
    } else if (conn->msg_type == UDW_TITLE) {
        uint32_t room = sizeof(conn->tbuf) - conn->tgot;
        uint32_t take = (uint32_t)n < room ? (uint32_t)n : room;
        if (take > 0) {
            memcpy(conn->tbuf + conn->tgot, p, take);
            conn->tgot += take;
        }
        if (conn->body_left == 0)
            conn_finish_title(conn);
    }
}

static void conn_on_message_end(struct udw_conn *conn)
{
    if (conn->msg_type == UDW_CLOSE) {
        if (conn->win) {
            udwm_destroy(conn->win);
            conn->win = NULL;
        }
    } else if (conn->msg_type == UDW_BLANK) {
        if (conn->win && conn->win->surf.px) {
            ud_surface_clear(&conn->win->surf, 0xFF000000u);
            udwm_invalidate(conn->win);
        }
    }
}

/* Сердце разбора: поток, который можно кормить любыми кусками write. */
void udwin_conn_feed(struct udw_conn *conn, const uint8_t *p, size_t n)
{
    while (n > 0) {
        if (conn->hdr_need == 0) {
            /* Стадия типа: первые 4 байта. */
            size_t take = 4u - (size_t)conn->hdr_have;
            if (take > n)
                take = n;
            memcpy(conn->hdr + conn->hdr_have, p, take);
            conn->hdr_have += (int)take;
            p += take;
            n -= take;
            if (conn->hdr_have < 4)
                break;
            conn->msg_type = rd32le(conn->hdr);
            conn->hdr_need = header_size_for(conn->msg_type);
            if (conn->hdr_need == 0) {
                /* Неизвестный тип: поток рассинхронизирован, сброс. */
                conn->hdr_have = 0;
                continue;
            }
            if (conn->hdr_need == 4) {
                conn_on_header(conn);
                conn_on_message_end(conn);
                conn->hdr_have = 0;
                conn->hdr_need = 0;
                continue;
            }
            continue;
        }
        if (conn->hdr_have < conn->hdr_need) {
            size_t take = (size_t)(conn->hdr_need - conn->hdr_have);
            if (take > n)
                take = n;
            memcpy(conn->hdr + conn->hdr_have, p, take);
            conn->hdr_have += (int)take;
            p += take;
            n -= take;
            if (conn->hdr_have < conn->hdr_need)
                break;
            conn_on_header(conn);
            continue;
        }
        /* Тело сообщения. */
        {
            size_t take = n;
            if ((uint64_t)take > conn->body_left)
                take = (size_t)conn->body_left;
            if (take > 0) {
                conn_on_body_bytes(conn, p, take);
                conn->body_left -= take;
                p += take;
                n -= take;
            }
            if (conn->body_left == 0) {
                conn_on_message_end(conn);
                conn->hdr_have = 0;
                conn->hdr_need = 0;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Привязка к открытому файлу (devfs)                                  */
/* ------------------------------------------------------------------ */

struct udw_conn *udwin_conn_for_file(struct vfs_file *file)
{
#ifndef UDWM_HOST_TEST
    struct udw_conn *conn;
    if (!file)
        return NULL;
    conn = (struct udw_conn *)file->f_private;
    if (conn)
        return conn;
    conn = udwin_conn_create();
    if (!conn)
        return NULL;
    file->f_private = conn;
    return conn;
#else
    (void)file;
    return NULL;
#endif
}

void udwin_conn_close(struct udw_conn *conn)
{
    if (!conn)
        return;
    if (conn->win) {
        conn->win->client_ctx = NULL;
        udwm_destroy(conn->win);
        conn->win = NULL;
    }
    free(conn);
}

#ifndef UDWM_HOST_TEST
long udwin_dev_read(struct vfs_file *file, void *buf, size_t count)
{
    struct udw_conn *conn = udwin_conn_for_file(file);
    struct udw_event *out = (struct udw_event *)buf;
    size_t max_ev, n = 0;
    if (!conn)
        return -ENOMEM;
    max_ev = count / sizeof(struct udw_event);
    if (max_ev == 0)
        return -EINVAL;
    for (;;) {
        while (n < max_ev && udwin_conn_pop(conn, &out[n]))
            n++;
        if (n > 0)
            return (ssize_t)(n * sizeof(struct udw_event));
        if (file->f_flags & O_NONBLOCK)
            return -EAGAIN;
        sched_yield();
    }
}

long udwin_dev_write(struct vfs_file *file, const void *buf, size_t count)
{
    struct udw_conn *conn = udwin_conn_for_file(file);
    if (!conn)
        return -ENOMEM;
    udwin_conn_feed(conn, (const uint8_t *)buf, count);
    return (long)count;
}

/* POLLIN пока есть события к программе; POLLOUT всегда: write копирует в
 * поверхность и никогда не блокируется. Значения Linux POLLIN/POLLOUT. */
unsigned udwin_dev_poll(struct vfs_file *file, unsigned events)
{
    struct udw_conn *conn;
    unsigned rev = 0x0004u; /* POLLOUT */
    (void)events;
    conn = udwin_conn_for_file(file);
    if (!conn)
        return 0x0008u; /* POLLERR */
    if (conn->en > 0)
        rev |= 0x0001u; /* POLLIN */
    return rev;
}

int udwin_dev_release(struct vfs_file *file)
{
    struct udw_conn *conn;
    if (!file)
        return 0;
    conn = (struct udw_conn *)file->f_private;
    file->f_private = NULL;
    udwin_conn_close(conn);
    return 0;
}
#endif
