/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - окно для программ Linux: устройство /dev/window.
 *
 * Собственный протокол взамен X/Wayland-сервера в ядре: программа открывает
 * /dev/window, пишет сообщения (каждое начинается с u32 type, little-endian),
 * читает события фиксированного размера (struct udw_event). Кадры - BGRA8888
 * как есть (поэтому подходит Xvfb-мост в userspace: один mmap, ноль копий в X).
 *
 *   UDW_OPEN  { type, width, height, flags }        завести окно (клиентская область)
 *   UDW_FRAME { type, width, height, stride } + кадр (stride в байтах, >= width*4)
 *   UDW_TITLE { type, len } + UTF-8                 заголовок окна
 *   UDW_CLOSE { type }                              программа закрывает окно сама
 *   UDW_BLANK { type }                              прежний кадр больше не показывать
 *   UDW_CURSOR { type, kind }                       вид указателя над окном (UDW_CUR_*)
 */
#ifndef GFX_UDWIN_H
#define GFX_UDWIN_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

enum {
    UDW_OPEN = 1,
    UDW_FRAME = 2,
    UDW_TITLE = 3,
    UDW_CLOSE = 4,
    UDW_BLANK = 5,
    UDW_CURSOR = 6
};

/* Виды указателя (как CursorKind рабочего стола); мост X11 шлёт сюда. */
enum {
    UDW_CUR_ARROW = 0,
    UDW_CUR_TEXT = 1,
    UDW_CUR_HAND = 2,
    UDW_CUR_EW = 3,
    UDW_CUR_NS = 4,
    UDW_CUR_NWSE = 5,
    UDW_CUR_NESW = 6,
    UDW_CUR_MOVE = 7
};

enum { UDW_F_DECOR = 1, UDW_F_TOPMOST = 2, UDW_F_NOSHADOW = 4 };

struct udw_open { uint32_t type, width, height, flags; };
struct udw_frame { uint32_t type, width, height, stride; };
struct udw_title { uint32_t type, len; };
struct udw_close { uint32_t type; };
struct udw_cursor { uint32_t type, kind; };

enum {
    UDW_EV_MOTION = 1,   /* x, y в клиентских координатах */
    UDW_EV_BUTTON = 2,   /* key: 1 левая, 2 средняя, 3 правая; pressed 0/1 */
    UDW_EV_WHEEL = 3,    /* dx, dy щелчки, dy>0 вверх */
    UDW_EV_KEY = 4,      /* key: ASCII/XKB-совместимый код; code: код inoutservice */
    UDW_EV_RESIZE = 5,   /* x, y - новый размер клиентской области */
    UDW_EV_CLOSE = 6,    /* пользователь нажал крестик; окно закрывает программа */
    UDW_EV_TEXT = 7      /* кусок текста: len и text */
};

#define UDW_MOD_SHIFT 1u
#define UDW_MOD_CTRL 2u
#define UDW_MOD_ALT 4u
#define UDW_MOD_META 8u

struct udw_event {
    uint32_t type;
    uint32_t time_ms;
    union {
        struct {
            int32_t x, y;
            uint32_t key;
            uint32_t code;
            uint32_t mods;
            uint32_t pressed;
            int32_t dx, dy;
        };
        struct {
            uint32_t len;
            char text[28];
        };
    };
};

struct udw_conn;
struct udw_conn *udwin_conn_create(void);
bool udwin_conn_pop(struct udw_conn *conn, struct udw_event *out);
void udwin_conn_feed(struct udw_conn *conn, const uint8_t *p, size_t n);

#endif /* GFX_UDWIN_H */
