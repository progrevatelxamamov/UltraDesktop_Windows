/*
 * OSL-реализации для оригинального libpayload USB-стека:
 * DMA (<4 ГиБ через pmm + реестр), TSC-udelay, сон только в потоке-владельце,
 * virt<->phys через HHDM offset (+ реестр MMIO-окон для BAR контроллера),
 * log-only fatal (поток-владелец паркуется - вся шина мёртва).
 * Подключение заголовков - kernel/include/libpayload.h.
 */
#include <libpayload.h>
#include <pci.h>
#undef free /* дальше нужен настоящий kernel free */

#include <mm/pmm.h>
#include <mm/vmm.h>
#include <scheduler/scheduler.h>
#include <io.h>

extern void *pmm_alloc_order(int order);
extern void pmm_free_order(void *addr, int order);

/* --- время ------------------------------------------------------------ */

static uint64_t osl_now_ns(void) { return sched_get_time_ns(); }

/* sched_get_time_ns() - тиковое время (гранулярность до 10 мс), для udelay
   нужен TSC: калибруем один раз по тиковому времени. */
static uint64_t g_tsc_per_us;

static void osl_calibrate_tsc(void)
{
	if (g_tsc_per_us) return;
	uint64_t t0 = osl_now_ns();
	uint64_t c0 = rdtsc();
	uint64_t guard = 0;
	while (osl_now_ns() - t0 < 20000000ull && ++guard < 800000000ull)
		__asm__ volatile("pause");
	uint64_t dt = osl_now_ns() - t0;
	uint64_t dc = rdtsc() - c0;
	if (dt >= 1000000ull)
		g_tsc_per_us = dc / (dt / 1000ull);
	if (!g_tsc_per_us) g_tsc_per_us = 1000; /* фолбэк: считать ~1 ГГц */
}

void udelay(unsigned usec)
{
	if (!g_tsc_per_us) osl_calibrate_tsc();
	uint64_t end = rdtsc() + (uint64_t)usec * g_tsc_per_us;
	while ((int64_t)(rdtsc() - end) < 0)
		__asm__ volatile("pause");
}

/* поток-владелец HC (may_nap): ставит glue при старте потока */
static uint64_t g_owner_tid;

void ud_osl_set_owner(uint64_t tid) { g_owner_tid = tid; }

static int osl_is_owner(void)
{
	thread_t *cur = sched_get_current();
	return cur && g_owner_tid && cur->tid == g_owner_tid;
}

void mdelay(unsigned msec)
{
	if (osl_is_owner())
		sched_sleep_ms(msec);
	else
		udelay(msec * 1000u);
}

void msleep(unsigned msec) { mdelay(msec); }

void usleep(unsigned usec)
{
	if (usec >= 1000)
		mdelay(usec / 1000u);
	else
		udelay(usec);
}

/* --- адреса: HHDM <-> физ. (DMA-память всегда ниже 4 ГиБ) ------------- */

#define UD_MMIO_MAX 4
static struct {
	uint64_t phys, virt, size;
} g_mmio_tab[UD_MMIO_MAX];
static int g_mmio_n;

void *ud_osl_map_mmio(uint64_t phys, uint64_t size)
{
	void *v = vmm_map_mmio(phys, size,
		PTE_PRESENT | PTE_WRITABLE | PTE_NX |
		PTE_CACHE_DISABLE | PTE_WRITE_THROUGH);
	if (v && g_mmio_n < UD_MMIO_MAX) {
		g_mmio_tab[g_mmio_n].phys = phys;
		g_mmio_tab[g_mmio_n].virt = (uint64_t)(uintptr_t)v;
		g_mmio_tab[g_mmio_n].size = size;
		++g_mmio_n;
	}
	return v;
}

uint64_t virt_to_phys(const void *v)
{
	uint64_t a = (uint64_t)(uintptr_t)v;
	for (int i = 0; i < g_mmio_n; ++i) {
		if (a >= g_mmio_tab[i].virt &&
		    a < g_mmio_tab[i].virt + g_mmio_tab[i].size)
			return g_mmio_tab[i].phys + (a - g_mmio_tab[i].virt);
	}
	return a - pmm_get_hhdmoffset();
}

void *phys_to_virt(uint64_t p)
{
	for (int i = 0; i < g_mmio_n; ++i) {
		if (p >= g_mmio_tab[i].phys &&
		    p < g_mmio_tab[i].phys + g_mmio_tab[i].size)
			return (void *)(uintptr_t)(g_mmio_tab[i].virt +
						   (p - g_mmio_tab[i].phys));
	}
	return (void *)(uintptr_t)(p + pmm_get_hhdmoffset());
}

/* --- DMA-alloc: страницы pmm ниже 4 ГиБ + реестр для free()/coherent --- */

#define UD_DMA_MAX 1024
typedef struct { void *ptr; void *base; int order; size_t size; } ud_dma_rec_t;
static ud_dma_rec_t g_dma_tab[UD_DMA_MAX];
static int g_dma_n;

void *dma_memalign(size_t align, size_t size)
{
	if (size == 0) size = 1;
	size_t total = size + (align > 4096 ? align : 0);
	size_t pages = (total + 4095) / 4096;
	int order = 0;
	while (((size_t)1 << order) < pages) ++order;
	if (order >= 10) return NULL;
	for (int t = 0; t < 16; ++t) {
		void *raw = pmm_alloc_order(order);
		if (!raw) return NULL;
		uintptr_t p = (uintptr_t)raw;
		if (align > 1)
			p = (p + (align - 1)) & ~(uintptr_t)(align - 1);
		uint64_t phys = virt_to_phys((void *)p);
		if (phys >= 0x100000000ull || phys + size >= 0x100000000ull) {
			pmm_free_order(raw, order);
			continue;
		}
		if (g_dma_n >= UD_DMA_MAX) { pmm_free_order(raw, order); return NULL; }
		memset((void *)p, 0, size);
		g_dma_tab[g_dma_n].ptr = (void *)p;
		g_dma_tab[g_dma_n].base = raw;
		g_dma_tab[g_dma_n].order = order;
		g_dma_tab[g_dma_n].size = size;
		++g_dma_n;
		return (void *)p;
	}
	return NULL;
}

int dma_coherent(void *p)
{
	uintptr_t q = (uintptr_t)p;
	for (int i = 0; i < g_dma_n; ++i) {
		uintptr_t b = (uintptr_t)g_dma_tab[i].ptr;
		if (q >= b && q < b + g_dma_tab[i].size) return 1;
	}
	return 0;
}

/* free() в оригинале libpayload: DMA-куски - реестр здесь, остальное -
   обычный kernel free (макрос free->ud_free ставится в libpayload.h). */
void ud_free(void *p)
{
	if (!p) return;
	for (int i = 0; i < g_dma_n; ++i) {
		if (g_dma_tab[i].ptr == p) {
			pmm_free_order(g_dma_tab[i].base, g_dma_tab[i].order);
			g_dma_tab[i] = g_dma_tab[g_dma_n - 1];
			--g_dma_n;
			return;
		}
	}
	free(p);
}

void *xzalloc(size_t size)
{
	void *p = malloc(size);
	if (p) memset(p, 0, size);
	return p;
}

void *memalign(size_t align, size_t size)
{
	if (align < 16) return malloc(size ? size : 1);
	return dma_memalign(align, size);
}

/* --- диагностика/фатальные пути ---------------------------------------- */

int vprintf(const char *fmt, va_list ap)
{
	char buf[1024];
	int n = stbsp_vsnprintf(buf, sizeof(buf), fmt, ap);
	if (n <= 0) return n;
	if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
	kprintf(0, "%s", buf);
	return n;
}

void fatal(const char *msg)
{
	/* В потоковой ОС парковаться нельзя: поток-владелец отвечает за всю
	   шину, его смерть = смерть USB. Только лог - вызывающий код
	   продолжит с кодом ошибки. */
	kprintf(0, "[xhci] FATAL: %s", msg ? msg : "(null)");
}

void halt(void)
{
	kprintf(0, "[xhci] HALT\r\n");
	for (;;)
		__asm__ volatile("hlt");
}

int dma_initialized(void) { return 1; }

int gettimeofday(struct timeval *tv, void *tz)
{
	(void)tz;
	uint64_t ns = sched_get_time_ns();
	if (tv) {
		tv->tv_sec = (time_t)(ns / 1000000000ull);
		tv->tv_usec = (long)((ns / 1000ull) % 1000000ull);
	}
	return 0;
}

/* --- PCI-заглушки (quirks.c; LP_USB_PCI=0, значения не используются) --- */

uint8_t pci_read_config8(pcidev_t dev, uint8_t where) { (void)dev; (void)where; return 0; }
uint16_t pci_read_config16(pcidev_t dev, uint8_t where) { (void)dev; (void)where; return 0; }
uint32_t pci_read_config32(pcidev_t dev, uint8_t where) { (void)dev; (void)where; return 0; }
void pci_write_config8(pcidev_t dev, uint8_t where, uint8_t val) { (void)dev; (void)where; (void)val; }
void pci_write_config16(pcidev_t dev, uint8_t where, uint16_t val) { (void)dev; (void)where; (void)val; }
void pci_write_config32(pcidev_t dev, uint8_t where, uint32_t val) { (void)dev; (void)where; (void)val; }
