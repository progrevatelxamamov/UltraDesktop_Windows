#include "drv/drivers/ps2.h"
#include <services/inoutservice.h>
#include <stb.h>

/* ========================================================================= */
/*                         ПОРТЫ И БИТЫ РЕГИСТРОВ                            */
/* ========================================================================= */

#define PS2_DATA_PORT           0x60
#define PS2_STATUS_PORT         0x64
#define PS2_CMD_PORT            0x64

/* Биты регистра статуса (Status Register 0x64) */
#define PS2_STATUS_OBF          (1 << 0) /* Output Buffer Full (данные готовы для чтения) */
#define PS2_STATUS_IBF          (1 << 1) /* Input Buffer Full (контроллер занят записью)   */
#define PS2_STATUS_SYS          (1 << 2) /* System Flag                                  */
#define PS2_STATUS_A2           (1 << 3) /* Command/Data Flag                            */
#define PS2_STATUS_INH          (1 << 4) /* Inhibit Flag (0 = клавиатура заблокирована)   */
#define PS2_STATUS_AUX          (1 << 5) /* 1 = ДАННЫЕ МЫШИ, 0 = ДАННЫЕ КЛАВИАТУРЫ       */
#define PS2_STATUS_TIMEOUT      (1 << 6) /* Time-out Error                               */
#define PS2_STATUS_PARITY       (1 << 7) /* Parity Error                                 */

/* Команды контроллера 8042 */
#define PS2_CMD_READ_CONFIG     0x20
#define PS2_CMD_WRITE_CONFIG    0x60
#define PS2_CMD_DISABLE_PORT2   0xA7
#define PS2_CMD_ENABLE_PORT2    0xA8
#define PS2_CMD_TEST_PORT2      0xA9
#define PS2_CMD_SELF_TEST       0xAA
#define PS2_CMD_TEST_PORT1      0xAB
#define PS2_CMD_DISABLE_PORT1   0xAD
#define PS2_CMD_ENABLE_PORT1    0xAE
#define PS2_CMD_WRITE_PORT2     0xD4

/* Ответы устройств */
#define PS2_RESP_ACK            0xFA
#define PS2_RESP_RESEND         0xFE
#define PS2_RESP_SELF_TEST_OK   0xAA

/* ========================================================================= */
/*                   НИЗКОУРОВНЕВЫЙ ВВОД/ВЫВОД И СПИНЛОК                     */
/* ========================================================================= */

typedef struct {
    volatile uint32_t lock;
} ps2_spinlock_t;

static ps2_spinlock_t s_ps2_lock = {0};

static inline void ps2_spin_lock(ps2_spinlock_t *l, uint64_t *rflags) {
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(*rflags) :: "memory");
    while (__atomic_test_and_set(&l->lock, __ATOMIC_ACQUIRE)) {
        __asm__ volatile("pause");
    }
}

static inline void ps2_spin_unlock(ps2_spinlock_t *l, uint64_t rflags) {
    __atomic_clear(&l->lock, __ATOMIC_RELEASE);
    __asm__ volatile("push %0; popfq" :: "r"(rflags) : "memory");
}

/* Неблокирующее взятие лока. Нужно для set_leds: broadcast вызывается из
   inout_push_event, в т.ч. из ps2_irq_handler, который УЖЕ держит s_ps2_lock.
   Повторное взятие того же спинлока тем же контекстом = вечный спин с cli. */
static inline bool ps2_spin_try_lock(ps2_spinlock_t *l, uint64_t *rflags) {
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(*rflags) :: "memory");
    if (__atomic_test_and_set(&l->lock, __ATOMIC_ACQUIRE)) {
        __asm__ volatile("push %0; popfq" :: "r"(*rflags) : "memory");
        return false;
    }
    return true;
}

/* Отложенная установка LED: если лок занят (мы в IRQ-обработчике),
   запоминаем байт и отправим в хвосте обработчика после unlock. */
static volatile uint8_t s_kbd_led_pending;
static volatile bool s_kbd_leds_deferred;

static inline uint8_t inb(uint16_t port) {
    uint8_t ret;
    __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile("outb %0, %1" :: "a"(val), "Nd"(port));
}

static inline void io_wait(void) {
    outb(0x80, 0);
}

/* Ожидание готовности контроллера принять байт (Input Buffer Clear) */
static bool ps2_wait_write(void) {
    uint32_t timeout = 100000;
    while (timeout--) {
        if ((inb(PS2_STATUS_PORT) & PS2_STATUS_IBF) == 0) return true;
        io_wait();
    }
    return false;
}

/* Ожидание готовности контроллера отдать байт (Output Buffer Full) */
static bool ps2_wait_read(void) {
    uint32_t timeout = 100000;
    while (timeout--) {
        if ((inb(PS2_STATUS_PORT) & PS2_STATUS_OBF) != 0) return true;
        io_wait();
    }
    return false;
}

/* ========================================================================= */
/*                       СОСТОЯНИЕ ДРАЙВЕРА И ПАРСЕРЫ                        */
/* ========================================================================= */

static inout_device_t *s_kbd_dev = NULL;
static inout_device_t *s_mouse_dev = NULL;

/* Парсер мыши */
static uint8_t s_mouse_packet[4];
static uint8_t s_mouse_idx = 0;
static bool    s_mouse_has_wheel = false;
static uint8_t s_mouse_packet_size = 3;

/* Парсер клавиатуры */
static bool s_kbd_extended = false;

/* Таблица сканкодов PS/2 (Set 1) в коды inoutservice */
static const uint16_t ps2_set1_map[128] = {
    [0x00] = KEY_RESERVED,
    [0x01] = KEY_ESC,       [0x02] = KEY_1,         [0x03] = KEY_2,
    [0x04] = KEY_3,         [0x05] = KEY_4,         [0x06] = KEY_5,
    [0x07] = KEY_6,         [0x08] = KEY_7,         [0x09] = KEY_8,
    [0x0A] = KEY_9,         [0x0B] = KEY_0,         [0x0C] = KEY_MINUS,
    [0x0D] = KEY_EQUAL,     [0x0E] = KEY_BACKSPACE, [0x0F] = KEY_TAB,
    [0x10] = KEY_Q,         [0x11] = KEY_W,         [0x12] = KEY_E,
    [0x13] = KEY_R,         [0x14] = KEY_T,         [0x15] = KEY_Y,
    [0x16] = KEY_U,         [0x17] = KEY_I,         [0x18] = KEY_O,
    [0x19] = KEY_P,         [0x1A] = KEY_LEFTBRACE, [0x1B] = KEY_RIGHTBRACE,
    [0x1C] = KEY_ENTER,     [0x1D] = KEY_LEFTCTRL,  [0x1E] = KEY_A,
    [0x1F] = KEY_S,         [0x20] = KEY_D,         [0x21] = KEY_F,
    [0x22] = KEY_G,         [0x23] = KEY_H,         [0x24] = KEY_J,
    [0x25] = KEY_K,         [0x26] = KEY_L,         [0x27] = KEY_SEMICOLON,
    [0x28] = KEY_APOSTROPHE,[0x29] = KEY_GRAVE,     [0x2A] = KEY_LEFTSHIFT,
    [0x2B] = KEY_BACKSLASH, [0x2C] = KEY_Z,         [0x2D] = KEY_X,
    [0x2E] = KEY_C,         [0x2F] = KEY_V,         [0x30] = KEY_B,
    [0x31] = KEY_N,         [0x32] = KEY_M,         [0x33] = KEY_COMMA,
    [0x34] = KEY_DOT,       [0x35] = KEY_SLASH,     [0x36] = KEY_RIGHTSHIFT,
    [0x37] = KEY_KPASTERISK,[0x38] = KEY_LEFTALT,   [0x39] = KEY_SPACE,
    [0x3A] = KEY_CAPSLOCK,  [0x3B] = KEY_F1,        [0x3C] = KEY_F2,
    [0x3D] = KEY_F3,        [0x3E] = KEY_F4,        [0x3F] = KEY_F5,
    [0x40] = KEY_F6,        [0x41] = KEY_F7,        [0x42] = KEY_F8,
    [0x43] = KEY_F9,        [0x44] = KEY_F10,       [0x45] = KEY_NUMLOCK,
    [0x46] = KEY_SCROLLLOCK,[0x47] = KEY_KP7,       [0x48] = KEY_KP8,
    [0x49] = KEY_KP9,       [0x4A] = KEY_KPMINUS,   [0x4B] = KEY_KP4,
    [0x4C] = KEY_KP5,       [0x4D] = KEY_KP6,       [0x4E] = KEY_KPPLUS,
    [0x4F] = KEY_KP1,       [0x50] = KEY_KP2,       [0x51] = KEY_KP3,
    [0x52] = KEY_KP0,       [0x53] = KEY_KPDOT,     [0x57] = KEY_F11,
    [0x58] = KEY_F12
};

/* ========================================================================= */
/*                          ОБРАБОТКА ПОТОКА ДАННЫХ                          */
/* ========================================================================= */

/* Внутренняя обработка одного байта клавиатуры */
static void ps2_kbd_handle_byte(uint8_t byte) {
    if (!s_kbd_dev) return;

    /* Префикс расширенного сканкода */
    if (byte == 0xE0) {
        s_kbd_extended = true;
        return;
    }

    bool released = (byte & 0x80) != 0;
    uint8_t scancode = byte & 0x7F;
    uint16_t key = KEY_RESERVED;

    if (s_kbd_extended) {
        s_kbd_extended = false;
        switch (scancode) {
            case 0x1C: key = KEY_KPENTER;   break;
            case 0x1D: key = KEY_RIGHTCTRL; break;
            case 0x35: key = KEY_KPSLASH;   break;
            case 0x38: key = KEY_RIGHTALT;  break;
            case 0x47: key = KEY_HOME;      break;
            case 0x48: key = KEY_UP;        break;
            case 0x49: key = KEY_PAGEUP;    break;
            case 0x4B: key = KEY_LEFT;      break;
            case 0x4D: key = KEY_RIGHT;     break;
            case 0x4F: key = KEY_END;       break;
            case 0x50: key = KEY_DOWN;      break;
            case 0x51: key = KEY_PAGEDOWN;  break;
            case 0x52: key = KEY_INSERT;    break;
            case 0x53: key = KEY_DELETE;    break;
            case 0x5B: key = KEY_LEFTMETA;  break;
            case 0x5C: key = KEY_RIGHTMETA; break;
            default: break;
        }
    } else {
        if (scancode < 128) key = ps2_set1_map[scancode];
    }

    if (key != KEY_RESERVED) {
        inout_push_event(s_kbd_dev, EV_KEY, key, released ? 0 : 1);
        inout_push_event(s_kbd_dev, EV_SYN, SYN_REPORT, 0);
    }
}

/* Внутренняя обработка одного байта мыши */
static void ps2_mouse_handle_byte(uint8_t byte) {
    if (!s_mouse_dev) return;

    /* Проверка синхронизации: Бит 3 первого байта ОБЯЗАН быть 1 */
    if (s_mouse_idx == 0 && !(byte & 0x08)) {
        /* Фаза сбилась: отбрасываем байт до получения валидного заголовка */
        return;
    }

    s_mouse_packet[s_mouse_idx++] = byte;

    /* Пакет собран */
    if (s_mouse_idx >= s_mouse_packet_size) {
        s_mouse_idx = 0;

        uint8_t flags = s_mouse_packet[0];

        /* Отбрасываем переполнения */
        if (flags & 0xC0) return;

        /* Знаковое расширение смещений X и Y */
        int32_t dx = (int32_t)s_mouse_packet[1];
        int32_t dy = (int32_t)s_mouse_packet[2];
        if (flags & 0x10) dx |= 0xFFFFFF00;
        if (flags & 0x20) dy |= 0xFFFFFF00;

        /* В стандарте PS/2 ось Y направлена вверх, в экранах — вниз */
        dy = -dy;

        /* Кнопки */
        bool btn_left   = (flags & 0x01) != 0;
        bool btn_right  = (flags & 0x02) != 0;
        bool btn_middle = (flags & 0x04) != 0;

        /* Отправка координат */
        if (dx != 0) inout_push_event(s_mouse_dev, EV_REL, REL_X, dx);
        if (dy != 0) inout_push_event(s_mouse_dev, EV_REL, REL_Y, dy);

        /* Колесико прокрутки (IntelliMouse 4-й байт) */
        if (s_mouse_has_wheel) {
            int8_t wheel = (int8_t)s_mouse_packet[3];
            if (wheel != 0) {
                inout_push_event(s_mouse_dev, EV_REL, REL_WHEEL, (int32_t)wheel);
            }
        }

        /* Отправка состояния кнопок */
        inout_push_event(s_mouse_dev, EV_KEY, BTN_LEFT,   btn_left   ? 1 : 0);
        inout_push_event(s_mouse_dev, EV_KEY, BTN_RIGHT,  btn_right  ? 1 : 0);
        inout_push_event(s_mouse_dev, EV_KEY, BTN_MIDDLE, btn_middle ? 1 : 0);

        inout_push_event(s_mouse_dev, EV_SYN, SYN_REPORT, 0);
    }
}

/* ========================================================================= */
/*              ЕДИНЫЙ ДЕМУЛЬТИПЛЕКСОР ПРЕРЫВАНИЙ (IRQ 1 / IRQ 12)           */
/* ========================================================================= */

static void ps2_flush_deferred_leds(void);

void ps2_irq_handler(void) {
    uint64_t flags;
    ps2_spin_lock(&s_ps2_lock, &flags);

    /* Вычитываем все байты из буфера, пока он не опустеет */
    while (inb(PS2_STATUS_PORT) & PS2_STATUS_OBF) {
        uint8_t status = inb(PS2_STATUS_PORT);
        uint8_t data = inb(PS2_DATA_PORT);

        /* Проверяем ошибки четности и таймаута */
        if (status & (PS2_STATUS_PARITY | PS2_STATUS_TIMEOUT)) {
            continue;
        }

        /*
         * ГЛАВНЫЙ АРБИТРАЖ:
         * Если Bit 5 (AUX) установлен — байт принадлежит мыши.
         * Если сброшен — клавиатуре.
         */
        if (status & PS2_STATUS_AUX) {
            ps2_mouse_handle_byte(data);
        } else {
            ps2_kbd_handle_byte(data);
        }
    }

    ps2_spin_unlock(&s_ps2_lock, flags);

    /* LED могли запросить изнутри обработчика (CapsLock по PS/2) - теперь
       лок свободен, можно отправить отложенную команду клавиатуре. */
    ps2_flush_deferred_leds();
}

/* ========================================================================= */
/*                      ОТПРАВКА КОМАНД УСТРОЙСТВАМ                          */
/* ========================================================================= */

static bool ps2_send_to_kbd(uint8_t val) {
    if (!ps2_wait_write()) return false;
    outb(PS2_DATA_PORT, val);
    if (!ps2_wait_read()) return false;
    return (inb(PS2_DATA_PORT) == PS2_RESP_ACK);
}

static bool ps2_send_to_mouse(uint8_t val) {
    if (!ps2_wait_write()) return false;
    outb(PS2_CMD_PORT, PS2_CMD_WRITE_PORT2); /* Префикс: "следующий байт для мыши" */
    if (!ps2_wait_write()) return false;
    outb(PS2_DATA_PORT, val);
    if (!ps2_wait_read()) return false;
    return (inb(PS2_DATA_PORT) == PS2_RESP_ACK);
}

static void ps2_kbd_send_leds_locked(uint8_t led_byte) {
    if (ps2_send_to_kbd(0xED)) {
        ps2_send_to_kbd(led_byte);
    }
}

void ps2_kbd_set_leds(bool num, bool caps, bool scroll) {
    uint8_t led_byte = 0;
    if (scroll) led_byte |= (1 << 0);
    if (num)    led_byte |= (1 << 1);
    if (caps)   led_byte |= (1 << 2);

    uint64_t flags;
    if (!ps2_spin_try_lock(&s_ps2_lock, &flags)) {
        /* Лок держит ps2_irq_handler (broadcast из push_event). Не спиннимся:
           отложим отправку до хвоста IRQ-обработчика. */
        s_kbd_led_pending = led_byte;
        s_kbd_leds_deferred = true;
        return;
    }
    s_kbd_leds_deferred = false;
    ps2_kbd_send_leds_locked(led_byte);
    ps2_spin_unlock(&s_ps2_lock, flags);
}

static void ps2_flush_deferred_leds(void) {
    if (!s_kbd_leds_deferred) return;
    uint64_t flags;
    if (!ps2_spin_try_lock(&s_ps2_lock, &flags)) return; /* следующий IRQ повторит */
    s_kbd_leds_deferred = false;
    ps2_kbd_send_leds_locked(s_kbd_led_pending);
    ps2_spin_unlock(&s_ps2_lock, flags);
}

static int ps2_kbd_led_callback(inout_device_t *dev, uint8_t leds) {
    (void)dev;
    ps2_kbd_set_leds((leds & INOUT_MOD_NUMLOCK) != 0,
                     (leds & INOUT_MOD_CAPSLOCK) != 0,
                     (leds & INOUT_MOD_SCROLLLOCK) != 0);
    return 0;
}

/* ========================================================================= */
/*                       ИНИЦИАЛИЗАЦИЯ КОНТРОЛЛЕРА                           */
/* ========================================================================= */

bool ps2_init(void) {
    uint64_t flags;
    ps2_spin_lock(&s_ps2_lock, &flags);

    kprintf(0, "[ps2] Initializing 8042 controller and devices...\n\r");

    /* Шаг 1: Отключаем оба порта на время конфигурации */
    ps2_wait_write();
    outb(PS2_CMD_PORT, PS2_CMD_DISABLE_PORT1);
    ps2_wait_write();
    outb(PS2_CMD_PORT, PS2_CMD_DISABLE_PORT2);

    /* Шаг 2: Сбрасываем мусор из буфера вывода */
    while (inb(PS2_STATUS_PORT) & PS2_STATUS_OBF) {
        inb(PS2_DATA_PORT);
    }

    /* Шаг 3: Читаем Configuration Byte */
    ps2_wait_write();
    outb(PS2_CMD_PORT, PS2_CMD_READ_CONFIG);
    ps2_wait_read();
    uint8_t config = inb(PS2_DATA_PORT);

    /*
     * Настраиваем:
     * Bit 0 = 1 (Прерывания Port 1 включены)
     * Bit 1 = 1 (Прерывания Port 2 включены)
     * Bit 6 = 1 (Включена трансляция Scancode Set 2 -> Set 1 для совместимости)
     */
    config |= (1 << 0) | (1 << 1) | (1 << 6);

    ps2_wait_write();
    outb(PS2_CMD_PORT, PS2_CMD_WRITE_CONFIG);
    ps2_wait_write();
    outb(PS2_DATA_PORT, config);

    /* Шаг 4: Включаем порты обратно */
    ps2_wait_write();
    outb(PS2_CMD_PORT, PS2_CMD_ENABLE_PORT1);
    ps2_wait_write();
    outb(PS2_CMD_PORT, PS2_CMD_ENABLE_PORT2);

    /* Шаг 5: Сброс и самотестирование клавиатуры */
    ps2_send_to_kbd(0xFF);
    ps2_wait_read();
    inb(PS2_DATA_PORT); /* 0xAA (BAT успешный) */

    /* Шаг 6: Сброс мыши */
    ps2_send_to_mouse(0xFF);
    ps2_wait_read();
    inb(PS2_DATA_PORT); /* 0xAA */
    ps2_wait_read();
    inb(PS2_DATA_PORT); /* 0x00 (Device ID) */

    /*
     * Шаг 7: Попытка активировать IntelliMouse (колесо прокрутки)
     * Магическая последовательность частот опроса: 200 -> 100 -> 80
     */
    ps2_send_to_mouse(0xF3); ps2_send_to_mouse(200);
    ps2_send_to_mouse(0xF3); ps2_send_to_mouse(100);
    ps2_send_to_mouse(0xF3); ps2_send_to_mouse(80);

    /* Запрашиваем ID устройства */
    ps2_send_to_mouse(0xF2);
    if (ps2_wait_read()) {
        uint8_t mouse_id = inb(PS2_DATA_PORT);
        if (mouse_id == 0x03) {
            s_mouse_has_wheel = true;
            s_mouse_packet_size = 4;
            kprintf(0, "[ps2] Mouse detected as IntelliMouse (Wheel Enabled).\n\r");
        } else {
            s_mouse_has_wheel = false;
            s_mouse_packet_size = 3;
            kprintf(0, "[ps2] Mouse detected as Standard 3-button PS/2.\n\r");
        }
    }

    /* Шаг 8: Включаем отправку пакетов мыши (Data Reporting) */
    ps2_send_to_mouse(0xF4);

    ps2_spin_unlock(&s_ps2_lock, flags);

    /* Регистрация в сервисе ввода */
    s_kbd_dev = inout_device_register(INOUT_DEV_KEYBOARD, "Standard PS/2 Keyboard", NULL);
    if (s_kbd_dev) {
        s_kbd_dev->set_leds = ps2_kbd_led_callback;
        /* Сразу показать уже включённые Caps/Num/Scroll (могли нажать до нас). */
        inout_leds_broadcast();
    }

    s_mouse_dev = inout_device_register(INOUT_DEV_MOUSE, "Standard PS/2 Mouse", NULL);

    kprintf(0, "[ps2] PS/2 Subsystem initialized and operational.\n\r");
    return true;
}