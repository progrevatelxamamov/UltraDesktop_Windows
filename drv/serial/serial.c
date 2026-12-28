#include <stdint.h>
#include <stddef.h>

#define EPERM        1
#define ENOENT       2
#define EIO          5
#define ENXIO        6
#define ENOMEM      12
#define EBUSY       16
#define ENODEV      19
#define EINVAL      22
#define ETIMEDOUT   110

#define COM1_PORT 0x3F8
#define SERIAL_TIMEOUT 100000

static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb(uint16_t port) {
    uint8_t ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static int serial_hw_init(void) {
    outb(COM1_PORT + 1, 0x00);
    outb(COM1_PORT + 3, 0x80);
    outb(COM1_PORT + 0, 0x03);
    outb(COM1_PORT + 1, 0x00);
    outb(COM1_PORT + 3, 0x03);
    outb(COM1_PORT + 2, 0xC7);
    outb(COM1_PORT + 4, 0x0B);

    outb(COM1_PORT + 4, 0x1E);
    outb(COM1_PORT + 0, 0xAE);
    if (inb(COM1_PORT + 0) != 0xAE) {
        return -ENODEV;
    }

    outb(COM1_PORT + 4, 0x0F);
    return 0;
}

int serial_putc(void *local_data, char c) {
    uint32_t timeout = SERIAL_TIMEOUT;

    while ((inb(COM1_PORT + 5) & 0x20) == 0) {
        if (--timeout == 0) {
            return -ETIMEDOUT;
        }
    }

    outb(COM1_PORT, c);
    return 0;
}

int serial_write(void *local_data, const char *str) {
    if (str == NULL) {
        return -EINVAL;
    }

    for (size_t i = 0; str[i] != '\0'; i++) {
        if (str[i] == '\n') {
            int err = serial_putc(NULL, '\r');
            if (err < 0) return err;
        }
        int err = serial_putc(NULL, str[i]);
        if (err < 0) return err;
    }

    return 0;
}

int driver_init(void) {
    int err = serial_hw_init();
    if (err < 0) {
        return err;
    }

    serial_write(NULL, "[SERIAL] Driver COM1 loaded\n");
    return 0;
}

void driver_exit(void) {
    serial_write(NULL, "[SERIAL] Driver COM1 unload\n");
}   

__attribute__((section(".modinfo")))
const char mod_info[] = "name=my_driver\0version=1.0\0module=SSinout\0type=consoleprint\0value=ForAllDisplays";
