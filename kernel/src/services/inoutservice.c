#include "services/inoutservice.h"
#include <stb.h>

#define EVENT_QUEUE_SIZE        512
#define MAX_HANDLERS            8
#define KEY_BITMAP_WORDS        ((KEY_MAX + 63) / 64)

/* ========================================================================= */
/*                              ВНУТРЕННЕЕ СОСТОЯНИЕ                         */
/* ========================================================================= */

/* Безопасный кольцевой буфер событий */
static inout_event_t s_event_queue[EVENT_QUEUE_SIZE];
static volatile uint32_t s_q_head = 0;
static volatile uint32_t s_q_tail = 0;

/* Список устройств и счетчики */
static inout_device_t *s_dev_list = NULL;
static uint32_t s_dev_counts[INOUT_DEV_UNKNOWN + 1] = {0};

/* Список слушателей (Event Listeners) */
typedef struct {
    inout_event_handler_t handler;
    void *user_data;
    bool active;
} handler_slot_t;

static handler_slot_t s_handlers[MAX_HANDLERS];

/* Агрегированное глобальное состояние */
static int32_t  s_cursor_x = 0;
static int32_t  s_cursor_y = 0;
static int32_t  s_screen_w = 1024;
static int32_t  s_screen_h = 768;
static uint32_t s_mouse_buttons = 0;
static uint32_t s_modifiers = 0;
static uint64_t s_key_bitmap[KEY_BITMAP_WORDS] = {0};
/* Lock-клавиши (Caps/Num/Scroll) переключились: разослать LED устройствам.
   Флаг ставится в update_state под отключёнными IRQ, сама рассылка -
   в push_event уже после irq_restore (колбэки могут ждать аппарат). */
static bool s_led_dirty = false;

/* ========================================================================= */
/*                          IRQ-БЕЗОПАСНЫЕ БЛОКИРОВКИ                        */
/* ========================================================================= */

static inline uint64_t irq_save(void) {
    uint64_t rflags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(rflags) :: "memory");
    return rflags;
}

static inline void irq_restore(uint64_t rflags) {
    __asm__ volatile("push %0; popfq" :: "r"(rflags) : "memory");
}

/* Примитивная реализация получения времени, если uACPI/таймер недоступен */
static uint64_t get_time_ns_internal(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (((uint64_t)hi << 32) | lo);
}

/* ========================================================================= */
/*                           ТАБЛИЦА ASCII-ТРАНСЛЯЦИИ                        */
/* ========================================================================= */

static const char ascii_map_normal[128] = {
    [KEY_ESC] = 27,
    [KEY_1] = '1', [KEY_2] = '2', [KEY_3] = '3', [KEY_4] = '4', [KEY_5] = '5',
    [KEY_6] = '6', [KEY_7] = '7', [KEY_8] = '8', [KEY_9] = '9', [KEY_0] = '0',
    [KEY_MINUS] = '-', [KEY_EQUAL] = '=', [KEY_BACKSPACE] = '\b', [KEY_TAB] = '\t',
    [KEY_Q] = 'q', [KEY_W] = 'w', [KEY_E] = 'e', [KEY_R] = 'r', [KEY_T] = 't',
    [KEY_Y] = 'y', [KEY_U] = 'u', [KEY_I] = 'i', [KEY_O] = 'o', [KEY_P] = 'p',
    [KEY_LEFTBRACE] = '[', [KEY_RIGHTBRACE] = ']', [KEY_ENTER] = '\n',
    [KEY_A] = 'a', [KEY_S] = 's', [KEY_D] = 'd', [KEY_F] = 'f', [KEY_G] = 'g',
    [KEY_H] = 'h', [KEY_J] = 'j', [KEY_K] = 'k', [KEY_L] = 'l',
    [KEY_SEMICOLON] = ';', [KEY_APOSTROPHE] = '\'', [KEY_GRAVE] = '`',
    [KEY_BACKSLASH] = '\\', [KEY_Z] = 'z', [KEY_X] = 'x', [KEY_C] = 'c',
    [KEY_V] = 'v', [KEY_B] = 'b', [KEY_N] = 'n', [KEY_M] = 'm',
    [KEY_COMMA] = ',', [KEY_DOT] = '.', [KEY_SLASH] = '/', [KEY_SPACE] = ' '
};

static const char ascii_map_shifted[128] = {
    [KEY_ESC] = 27,
    [KEY_1] = '!', [KEY_2] = '@', [KEY_3] = '#', [KEY_4] = '$', [KEY_5] = '%',
    [KEY_6] = '^', [KEY_7] = '&', [KEY_8] = '*', [KEY_9] = '(', [KEY_0] = ')',
    [KEY_MINUS] = '_', [KEY_EQUAL] = '+', [KEY_BACKSPACE] = '\b', [KEY_TAB] = '\t',
    [KEY_Q] = 'Q', [KEY_W] = 'W', [KEY_E] = 'E', [KEY_R] = 'R', [KEY_T] = 'T',
    [KEY_Y] = 'Y', [KEY_U] = 'U', [KEY_I] = 'I', [KEY_O] = 'O', [KEY_P] = 'P',
    [KEY_LEFTBRACE] = '{', [KEY_RIGHTBRACE] = '}', [KEY_ENTER] = '\n',
    [KEY_A] = 'A', [KEY_S] = 'S', [KEY_D] = 'D', [KEY_F] = 'F', [KEY_G] = 'G',
    [KEY_H] = 'H', [KEY_J] = 'J', [KEY_K] = 'K', [KEY_L] = 'L',
    [KEY_SEMICOLON] = ':', [KEY_APOSTROPHE] = '"', [KEY_GRAVE] = '~',
    [KEY_BACKSLASH] = '|', [KEY_Z] = 'Z', [KEY_X] = 'X', [KEY_C] = 'C',
    [KEY_V] = 'V', [KEY_B] = 'B', [KEY_N] = 'N', [KEY_M] = 'M',
    [KEY_COMMA] = '<', [KEY_DOT] = '>', [KEY_SLASH] = '?', [KEY_SPACE] = ' '
};

char inout_keycode_to_ascii(uint16_t code, uint32_t modifiers) {
    if (code >= 128) return 0;

    bool shift = (modifiers & INOUT_MOD_SHIFT) != 0;
    bool caps  = (modifiers & INOUT_MOD_CAPSLOCK) != 0;

    char c = shift ? ascii_map_shifted[code] : ascii_map_normal[code];

    /* CapsLock инвертирует регистр только для букв */
    if (caps && c >= 'a' && c <= 'z') {
        c = (char)(c - 'a' + 'A');
    } else if (caps && c >= 'A' && c <= 'Z') {
        c = (char)(c - 'A' + 'a');
    }

    return c;
}

/* ========================================================================= */
/*                          ОБРАБОТКА СОСТОЯНИЯ                              */
/* ========================================================================= */

static void inout_update_state(uint16_t type, uint16_t code, int32_t value) {
    if (type == EV_REL) {
        if (code == REL_X) {
            s_cursor_x += value;
            if (s_cursor_x < 0) s_cursor_x = 0;
            if (s_cursor_x >= s_screen_w) s_cursor_x = s_screen_w - 1;
        } else if (code == REL_Y) {
            s_cursor_y += value;
            if (s_cursor_y < 0) s_cursor_y = 0;
            if (s_cursor_y >= s_screen_h) s_cursor_y = s_screen_h - 1;
        }
    } else if (type == EV_ABS) {
        if (code == ABS_X) {
            s_cursor_x = value;
            if (s_cursor_x < 0) s_cursor_x = 0;
            if (s_cursor_x >= s_screen_w) s_cursor_x = s_screen_w - 1;
        } else if (code == ABS_Y) {
            s_cursor_y = value;
            if (s_cursor_y < 0) s_cursor_y = 0;
            if (s_cursor_y >= s_screen_h) s_cursor_y = s_screen_h - 1;
        }
    } else if (type == EV_KEY) {
        /* Кнопки мыши */
        if (code >= BTN_LEFT && code <= BTN_EXTRA) {
            uint32_t bit = 1 << (code - BTN_LEFT);
            if (value) s_mouse_buttons |= bit;
            else s_mouse_buttons &= ~bit;
        }

        /* Битовая карта клавиатуры */
        if (code < KEY_MAX) {
            uint32_t word = code / 64;
            uint64_t bit = 1ULL << (code % 64);
            if (value) s_key_bitmap[word] |= bit;
            else s_key_bitmap[word] &= ~bit;
        }

        /* Обновление клавиш-модификаторов */
        switch (code) {
            case KEY_LEFTSHIFT:
            case KEY_RIGHTSHIFT:
                if (value) s_modifiers |= INOUT_MOD_SHIFT;
                else s_modifiers &= ~INOUT_MOD_SHIFT;
                break;
            case KEY_LEFTCTRL:
            case KEY_RIGHTCTRL:
                if (value) s_modifiers |= INOUT_MOD_CTRL;
                else s_modifiers &= ~INOUT_MOD_CTRL;
                break;
            case KEY_LEFTALT:
            case KEY_RIGHTALT:
                if (value) s_modifiers |= INOUT_MOD_ALT;
                else s_modifiers &= ~INOUT_MOD_ALT;
                break;
            case KEY_LEFTMETA:
            case KEY_RIGHTMETA:
                if (value) s_modifiers |= INOUT_MOD_SUPER;
                else s_modifiers &= ~INOUT_MOD_SUPER;
                break;
            case KEY_CAPSLOCK:
                if (value == 1) { s_modifiers ^= INOUT_MOD_CAPSLOCK; s_led_dirty = true; }
                break;
            case KEY_NUMLOCK:
                if (value == 1) { s_modifiers ^= INOUT_MOD_NUMLOCK; s_led_dirty = true; }
                break;
            case KEY_SCROLLLOCK:
                if (value == 1) { s_modifiers ^= INOUT_MOD_SCROLLLOCK; s_led_dirty = true; }
                break;
            default:
                break;
        }
    }
}

/* ========================================================================= */
/*                              РЕАЛИЗАЦИЯ API                               */
/* ========================================================================= */

void inout_init(void) {
    s_q_head = 0;
    s_q_tail = 0;
    s_dev_list = NULL;
    for (int i = 0; i < MAX_HANDLERS; i++) {
        s_handlers[i].active = false;
    }
    kprintf(0, "[inoutservice] Subsystem initialized successfully.\n\r");
}

inout_device_t *inout_device_register(inout_dev_type_t type, const char *model, void *priv) {
    static inout_device_t dev_pool[32];
    static uint32_t pool_idx = 0;

    if (pool_idx >= 32) return NULL;
    inout_device_t *dev = &dev_pool[pool_idx++];

    dev->type = type;
    dev->priv = priv;
    {
        size_t mi = 0;
        while (model && model[mi] && mi < sizeof(dev->model) - 1) {
            dev->model[mi] = model[mi];
            mi++;
        }
        dev->model[mi] = '\0';
    }
    dev->set_leds = NULL;
    dev->id = s_dev_counts[type]++;

    const char *prefix = "input";
    switch (type) {
        case INOUT_DEV_KEYBOARD: prefix = "kbd"; break;
        case INOUT_DEV_MOUSE:    prefix = "mouse"; break;
        case INOUT_DEV_TOUCHPAD: prefix = "touchpad"; break;
        case INOUT_DEV_JOYSTICK: prefix = "js"; break;
        default: break;
    }

    /* Формирование имени (например, kbd0, mouse0) */
    uint32_t len = 0;
    while (prefix[len]) { dev->name[len] = prefix[len]; len++; }
    dev->name[len++] = '0' + (char)dev->id;
    dev->name[len] = '\0';

    uint64_t flags = irq_save();
    dev->next = s_dev_list;
    s_dev_list = dev;
    irq_restore(flags);

    kprintf(0, "[inoutservice] Registered device '%s' (Model: %s)\n\r", dev->name, model ? model : "Generic");
    return dev;
}

void inout_device_unregister(inout_device_t *dev) {
    if (!dev) return;

    uint64_t flags = irq_save();
    inout_device_t **curr = &s_dev_list;
    while (*curr) {
        if (*curr == dev) {
            *curr = dev->next;
            break;
        }
        curr = &(*curr)->next;
    }
    irq_restore(flags);
}

void inout_push_event(inout_device_t *dev, uint16_t type, uint16_t code, int32_t value) {
    (void)dev;
    uint64_t flags = irq_save();

    /* Обновляем глобальное состояние */
    inout_update_state(type, code, value);

    /* Формируем событие */
    inout_event_t ev;
    ev.timestamp_ns = get_time_ns_internal();
    ev.type = type;
    ev.code = code;
    ev.value = value;

    /* Запись в кольцевой буфер */
    uint32_t next_head = (s_q_head + 1) % EVENT_QUEUE_SIZE;
    if (next_head != s_q_tail) {
        s_event_queue[s_q_head] = ev;
        s_q_head = next_head;
    }

    /* Уведомление прямых слушателей */
    for (int i = 0; i < MAX_HANDLERS; i++) {
        if (s_handlers[i].active && s_handlers[i].handler) {
            s_handlers[i].handler(&ev, s_handlers[i].user_data);
        }
    }

    irq_restore(flags);

    /* Рассылка состояния lock-LED всем клавиатурам (PS/2, USB HID...).
       Байт - биты INOUT_MOD_*; каждый драйвер трактует их по-своему. */
    if (s_led_dirty) {
        s_led_dirty = false;
        inout_leds_broadcast();
    }
}

void inout_leds_broadcast(void) {
    uint8_t leds = (uint8_t)(s_modifiers & (INOUT_MOD_CAPSLOCK | INOUT_MOD_NUMLOCK | INOUT_MOD_SCROLLLOCK));
    for (inout_device_t *d = s_dev_list; d; d = d->next) {
        if (d->type == INOUT_DEV_KEYBOARD && d->set_leds)
            d->set_leds(d, leds);
    }
}

bool inout_pop_event(inout_event_t *out_ev) {
    uint64_t flags = irq_save();
    if (s_q_head == s_q_tail) {
        irq_restore(flags);
        return false;
    }

    *out_ev = s_event_queue[s_q_tail];
    s_q_tail = (s_q_tail + 1) % EVENT_QUEUE_SIZE;

    irq_restore(flags);
    return true;
}

int inout_register_handler(inout_event_handler_t handler, void *user_data) {
    uint64_t flags = irq_save();
    for (int i = 0; i < MAX_HANDLERS; i++) {
        if (!s_handlers[i].active) {
            s_handlers[i].handler = handler;
            s_handlers[i].user_data = user_data;
            s_handlers[i].active = true;
            irq_restore(flags);
            return i;
        }
    }
    irq_restore(flags);
    return -1;
}

void inout_set_screen_bounds(int32_t width, int32_t height) {
    uint64_t flags = irq_save();
    s_screen_w = width > 0 ? width : 1;
    s_screen_h = height > 0 ? height : 1;
    if (s_cursor_x >= s_screen_w) s_cursor_x = s_screen_w - 1;
    if (s_cursor_y >= s_screen_h) s_cursor_y = s_screen_h - 1;
    irq_restore(flags);
}

void inout_get_cursor(int32_t *x, int32_t *y) {
    uint64_t flags = irq_save();
    if (x) *x = s_cursor_x;
    if (y) *y = s_cursor_y;
    irq_restore(flags);
}

uint32_t inout_get_mouse_buttons(void) {
    return s_mouse_buttons;
}

uint32_t inout_get_modifiers(void) {
    return s_modifiers;
}

bool inout_is_key_pressed(uint16_t keycode) {
    if (keycode >= KEY_MAX) return false;
    uint32_t word = keycode / 64;
    uint64_t bit = 1ULL << (keycode % 64);
    return (s_key_bitmap[word] & bit) != 0;
}
inout_device_t *inout_device_list(void) {
    return s_dev_list;
}
