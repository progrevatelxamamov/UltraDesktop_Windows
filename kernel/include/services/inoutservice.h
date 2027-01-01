#ifndef SERVICES_INOUTSERVICE_H
#define SERVICES_INOUTSERVICE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ========================================================================= */
/*                              ТИПЫ СОБЫТИЙ                                 */
/* ========================================================================= */

#define EV_SYN                  0x00    /* Синхронизация группы событий     */
#define EV_KEY                  0x01    /* Нажатие/отпускание кнопки/клавиши */
#define EV_REL                  0x02    /* Относительное смещение (мышь)    */
#define EV_ABS                  0x03    /* Абсолютное смещение (тачпад/джой)*/
#define EV_MSC                  0x04    /* Сырые данные / сканкоды          */
#define EV_LED                  0x11    /* Индикаторы (Caps, NumLock)       */
#define EV_MAX                  0x1F

#define SYN_REPORT              0       /* Завершение единого пакета        */

/* ========================================================================= */
/*                         ОСИ И КООРДИНАТЫ (REL / ABS)                      */
/* ========================================================================= */

#define REL_X                   0x00
#define REL_Y                   0x01
#define REL_Z                   0x02
#define REL_WHEEL               0x08    /* Вертикальное колесо мыши         */
#define REL_HWHEEL              0x06    /* Горизонтальное колесо            */

#define ABS_X                   0x00    /* Абсолютная координата X          */
#define ABS_Y                   0x01    /* Абсолютная координата Y          */
#define ABS_Z                   0x02
#define ABS_PRESSURE            0x18    /* Сила нажатия (тачпад/стилус)     */
#define ABS_HAT0X               0x10    /* D-Pad геймпада (горизонталь)     */
#define ABS_HAT0Y               0x11    /* D-Pad геймпада (вертикаль)       */

/* ========================================================================= */
/*                   КОДЫ КЛАВИШ И КНОПОК (СТАНДАРТ EVDEV)                  */
/* ========================================================================= */

enum inout_keycode {
    KEY_RESERVED = 0,
    KEY_ESC = 1, KEY_1 = 2, KEY_2 = 3, KEY_3 = 4, KEY_4 = 5,
    KEY_5 = 6, KEY_6 = 7, KEY_7 = 8, KEY_8 = 9, KEY_9 = 10,
    KEY_0 = 11, KEY_MINUS = 12, KEY_EQUAL = 13, KEY_BACKSPACE = 14,
    KEY_TAB = 15, KEY_Q = 16, KEY_W = 17, KEY_E = 18, KEY_R = 19,
    KEY_T = 20, KEY_Y = 21, KEY_U = 22, KEY_I = 23, KEY_O = 24,
    KEY_P = 25, KEY_LEFTBRACE = 26, KEY_RIGHTBRACE = 27, KEY_ENTER = 28,
    KEY_LEFTCTRL = 29, KEY_A = 30, KEY_S = 31, KEY_D = 32, KEY_F = 33,
    KEY_G = 34, KEY_H = 35, KEY_J = 36, KEY_K = 37, KEY_L = 38,
    KEY_SEMICOLON = 39, KEY_APOSTROPHE = 40, KEY_GRAVE = 41,
    KEY_LEFTSHIFT = 42, KEY_BACKSLASH = 43, KEY_Z = 44, KEY_X = 45,
    KEY_C = 46, KEY_V = 47, KEY_B = 48, KEY_N = 49, KEY_M = 50,
    KEY_COMMA = 51, KEY_DOT = 52, KEY_SLASH = 53, KEY_RIGHTSHIFT = 54,
    KEY_KPASTERISK = 55, KEY_LEFTALT = 56, KEY_SPACE = 57, KEY_CAPSLOCK = 58,
    KEY_F1 = 59, KEY_F2 = 60, KEY_F3 = 61, KEY_F4 = 62, KEY_F5 = 63,
    KEY_F6 = 64, KEY_F7 = 65, KEY_F8 = 66, KEY_F9 = 67, KEY_F10 = 68,
    KEY_NUMLOCK = 69, KEY_SCROLLLOCK = 70,
    KEY_KP7 = 71, KEY_KP8 = 72, KEY_KP9 = 73, KEY_KPMINUS = 74,
    KEY_KP4 = 75, KEY_KP5 = 76, KEY_KP6 = 77, KEY_KPPLUS = 78,
    KEY_KP1 = 79, KEY_KP2 = 80, KEY_KP3 = 81, KEY_KP0 = 82, KEY_KPDOT = 83,
    KEY_F11 = 87, KEY_F12 = 88,
    KEY_KPENTER = 96, KEY_RIGHTCTRL = 97, KEY_KPSLASH = 98, KEY_RIGHTALT = 100,
    KEY_HOME = 102, KEY_UP = 103, KEY_PAGEUP = 104,
    KEY_LEFT = 105, KEY_RIGHT = 106, KEY_END = 107, KEY_DOWN = 108, KEY_PAGEDOWN = 109,
    KEY_INSERT = 110, KEY_DELETE = 111,
    KEY_LEFTMETA = 125, KEY_RIGHTMETA = 126,

    /* Кнопки мыши */
    BTN_MISC = 0x100,
    BTN_LEFT = 0x110,
    BTN_RIGHT = 0x111,
    BTN_MIDDLE = 0x112,
    BTN_SIDE = 0x113,
    BTN_EXTRA = 0x114,

    /* Кнопки джойстика / геймпада */
    BTN_GAMEPAD = 0x130,
    BTN_A = 0x130,
    BTN_B = 0x131,
    BTN_X = 0x132,
    BTN_Y = 0x133,
    BTN_TL = 0x134,
    BTN_TR = 0x135,
    BTN_SELECT = 0x13a,
    BTN_START = 0x13b,
    BTN_MODE = 0x13c,
    BTN_THUMBL = 0x13d,
    BTN_THUMBR = 0x13e,

    KEY_MAX = 0x1FF
};

/* ========================================================================= /
/ МОДИФИКАТОРЫ И ФЛАГИ /
/ ========================================================================= */

#define INOUT_MOD_SHIFT (1 << 0)
#define INOUT_MOD_CTRL (1 << 1)
#define INOUT_MOD_ALT (1 << 2)
#define INOUT_MOD_SUPER (1 << 3)
#define INOUT_MOD_CAPSLOCK (1 << 4)
#define INOUT_MOD_NUMLOCK (1 << 5)
#define INOUT_MOD_SCROLLLOCK (1 << 6)

/* Типы зарегистрированных устройств */
typedef enum {
INOUT_DEV_KEYBOARD,
INOUT_DEV_MOUSE,
INOUT_DEV_TOUCHPAD,
INOUT_DEV_JOYSTICK,
INOUT_DEV_TABLET,
INOUT_DEV_UNKNOWN
} inout_dev_type_t;

/* Структура одного нормализованного события */
typedef struct {
    uint64_t timestamp_ns;
    uint16_t type; /* EV_KEY, EV_REL, EV_ABS ... */
    uint16_t code; /* KEY_A, REL_X, BTN_LEFT ... */
    int32_t value; /* 0/1/2 для клавиш, delta/coord для осей */
} inout_event_t;

/* Дескриптор устройства ввода */
typedef struct inout_device {
    char name[32]; /* kbd0, mouse0, js0 ... */
    char model[48]; /* Модель для /sys (например "Standard PS/2 Keyboard") */
    inout_dev_type_t type;
    uint32_t id;
    void* priv; /* Контекст драйвера (PS/2, USB HID, etc.) */

    /* Опциональный callback драйвера для обратной связи (включение LED и т.д.) */
    int (*set_leds)(struct inout_device *dev, uint8_t leds);

    struct inout_device *next;
} inout_device_t;

/* Callback для подписчиков (GUI / терминал) */
typedef void (*inout_event_handler_t)(const inout_event_t *ev, void *user_data);

/* ========================================================================= /
/ API СЕРВИСА /
/ ========================================================================= */

void inout_init(void);

/* Регистрация и удаление устройств (вызывается драйверами) */
inout_device_t *inout_device_register(inout_dev_type_t type, const char *model, void *priv);
void inout_device_unregister(inout_device_t *dev);

/* Отправка события из драйвера (IRQ-safe) */
void inout_push_event(inout_device_t *dev, uint16_t type, uint16_t code, int32_t value);

/* Разослать текущее состояние Caps/Num/Scroll Lock всем клавиатурам
   (вызывать после назначения dev->set_leds, чтобы новая клавиатура сразу
   показала актуальные индикаторы). Байт - биты INOUT_MOD_*. */
void inout_leds_broadcast(void);

/* Чтение событий из центрального кольцевого буфера */
bool inout_pop_event(inout_event_t *out_ev);

inout_device_t *inout_device_list(void);

/* Подписка на поток событий в реальном времени */
int inout_register_handler(inout_event_handler_t handler, void *user_data);

/* Настройка экрана для ограничения координат виртуального курсора */
void inout_set_screen_bounds(int32_t width, int32_t height);

/* Опрос глобального состояния ввода */
void inout_get_cursor(int32_t *x, int32_t *y);
uint32_t inout_get_mouse_buttons(void);
uint32_t inout_get_modifiers(void);
bool inout_is_key_pressed(uint16_t keycode);

/* Утилита: трансляция сканкода в ASCII с учетом регистра */
char inout_keycode_to_ascii(uint16_t code, uint32_t modifiers);

#endif /* SERVICES_INOUTSERVICE_H */