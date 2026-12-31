#ifndef __LIBPAYLOAD_H
#define __LIBPAYLOAD_H

/*
 * OSL (operating-system layer) для оригинального USB-стека libpayload
 * (coreboot). Заменяет собой одноимённый заголовок libpayload: типы,
 * DMA/время/адресация, printf/fatal. Реализации - ud_osl.c.
 * Сами файлы libpayload в src/drv/drivers/usb/ лежат без изменений.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <kconfig.h>
#include <stb.h>
#include <arch/barrier.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t   s8;
typedef int16_t  s16;
typedef int32_t  s32;
typedef int64_t  s64;

#ifndef __packed
#define __packed __attribute__((packed))
#endif

#ifndef __printf
#define __printf(a, b) __attribute__((format(printf, a, b)))
#endif

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif
#ifndef ALIGN
#define ALIGN(x, a) (((x) + (a) - 1) & ~((a) - 1))
#endif

/* время: udelay крутится по TSC, mdelay спит только в потоке-владельце */
void udelay(unsigned usec);
void mdelay(unsigned msec);
void msleep(unsigned msec);
void usleep(unsigned usec);

/* DMA: память всегда ниже 4 ГиБ (xHCI 32-битные DMA-указатели) */
void *dma_memalign(size_t align, size_t size);
int dma_coherent(void *p);
void *memalign(size_t align, size_t size);
void *xzalloc(size_t size);
void ud_free(void *p);
/* free() оригинала: DMA-куски - в реестр, остальное - обычный kernel free */
#define free(p) ud_free(p)

/* адреса: регистрация MMIO-окон для phys_to_virt (BAR контроллера) */
uint64_t virt_to_phys(const void *v);
void *phys_to_virt(uint64_t p);
void *ud_osl_map_mmio(uint64_t phys, uint64_t size);
void ud_osl_set_owner(uint64_t tid);
int ud_osl_is_owner(void);

/* MMIO-доступ, как в libpayload arch/io.h */
static inline u32 read32(const volatile void *addr)
{
	return *(const volatile u32 *)addr;
}
static inline void write32(volatile void *addr, u32 val)
{
	*(volatile u32 *)addr = val;
}

#ifndef div_round_up
#define div_round_up(x, y) (((x) + (y) - 1) / (y))
#endif

/* network byte order (usbmsc CBW/CSW): на little-endian это bswap */
static inline u32 htonl(u32 x) { return __builtin_bswap32(x); }
static inline u32 ntohl(u32 x) { return __builtin_bswap32(x); }
static inline u16 htons(u16 x) { return __builtin_bswap16(x); }
static inline u16 ntohs(u16 x) { return __builtin_bswap16(x); }
#define htonw htons
#define ntohw ntohs

int dma_initialized(void);

/* время для usbmsc (TUR-ожидание): только разности, монотонные часы OSL */
typedef int64_t time_t;
struct timeval { time_t tv_sec; long tv_usec; };
int gettimeofday(struct timeval *tv, void *tz);

/* диагностика/фатальные пути: fatal только логирует (поток не паркуем) */
void fatal(const char *msg);
void halt(void);
int vprintf(const char *fmt, va_list ap);
#define printf(...) kprintf(0, __VA_ARGS__)

#endif
