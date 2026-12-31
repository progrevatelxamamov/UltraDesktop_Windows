/*
 * Glue драйвера xHCI поверх оригинального libpayload USB-стека:
 * PCI-проба (drvm) -> usb_add_mmio_hc() -> поток-владелец крутит
 * оригинальный usb_poll() (root/xhub hotplug, HID poll - всё внутри ядра).
 * MSC: оригинальный usbmsc (BOT) + mailbox в diskservice - тот же
 * single-owner контракт, что был в монолитной версии: readwrite_blocks()
 * дёргать можно только из потока-владельца, остальные потоки ждут mailbox.
 */
#include <libpayload.h>
#include <usb/usb.h>
#include <usb/usbmsc.h>
#include <usb/usbdisk.h>
#include <drv/drvm.h>
#include <scheduler/scheduler.h>
#include <services/diskservice.h>

/* --- MSC: mailbox поверх оригинального usbmsc --- */

typedef struct ud_msc {
	usbdev_t *dev;
	usbmsc_inst_t *inst;
	char model[48];
	disk_t *disk;
	volatile int dead;
	volatile int mb_state;	/* 0 idle, 1 pending, 2 done, 3 занят полями */
	volatile int mb_write;
	uint64_t mb_lba;
	uint32_t mb_count;
	void *mb_buf;
	int mb_result;
	struct ud_msc *next;
} ud_msc_t;

static ud_msc_t *g_mscs;

static int ud_msc_disk_rw(disk_t *disk, uint64_t lba, uint32_t count,
			  void *buf, int write)
{
	ud_msc_t *m = (ud_msc_t *)disk->priv;
	if (!m || !m->dev || m->dead) return -1;
	if (count == 0) return 0;
	/* Контекст самого владельца xHCI (usb_poll -> usbdisk_create ->
	 * disk_register -> notify -> automount читает диск): mailbox
	 * обслуживает владелец, ждать себя - дедлок всего USB (HID вставал,
	 * ls /dev вис). Выполняем напрямую, как ud_msc_service. */
	if (ud_osl_is_owner()) {
		if (!m->inst || m->inst->ready != USB_MSC_READY ||
		    lba + count > 0x7fffffffULL)
			return -1;
		return readwrite_blocks(m->dev, (int)lba, (int)count,
				     write ? cbw_direction_data_out
					       : cbw_direction_data_in,
				     (u8 *)buf) == 0 ? 0 : -1;
	}
	/* один запрос за раз: 0 -> занят полями (3) -> pending (1) -> done (2) */
	for (;;) {
		if (m->dead) return -1;
		int prev = __sync_val_compare_and_swap((int *)&m->mb_state, 0, 3);
		if (prev == 0) break;
		if (prev == 2) __sync_lock_test_and_set((int *)&m->mb_state, 0);
		sched_sleep_ms(1);
	}
	if (m->dead) {
		__sync_lock_test_and_set((int *)&m->mb_state, 0);
		return -1;
	}
	m->mb_write = write;
	m->mb_lba = lba;
	m->mb_count = count;
	m->mb_buf = buf;
	__asm__ volatile("mfence" ::: "memory");
	m->mb_state = 1;   /* поток-владелец подхватит */
	while (m->mb_state == 1)
		sched_sleep_ms(1);
	int r = m->mb_result;
	__sync_lock_test_and_set((int *)&m->mb_state, 0);
	return r;
}

static int ud_msc_read_cb(disk_t *disk, uint64_t lba, uint32_t count, void *buf)
{
	return ud_msc_disk_rw(disk, lba, count, buf, 0);
}
static int ud_msc_write_cb(disk_t *disk, uint64_t lba, uint32_t count, const void *buf)
{
	return ud_msc_disk_rw(disk, lba, count, (void *)buf, 1);
}
static int ud_msc_flush_cb(disk_t *disk)
{
	(void)disk;
	return 0;
}

static const disk_ops_t g_ud_msc_ops = {
	.read_blocks = ud_msc_read_cb,
	.write_blocks = ud_msc_write_cb,
	.flush = ud_msc_flush_cb,
};

static int ud_msc_service(ud_msc_t *m)
{
	if (m->mb_state != 1) return 0;
	int r = -1;
	if (!m->dead && m->dev && m->inst &&
	    m->inst->ready == USB_MSC_READY &&
	    m->mb_lba + m->mb_count <= 0x7fffffffULL) {
		r = readwrite_blocks(m->dev, (int)m->mb_lba, (int)m->mb_count,
				     m->mb_write ? cbw_direction_data_out
						 : cbw_direction_data_in,
				     (u8 *)m->mb_buf) == 0 ? 0 : -1;
	}
	m->mb_result = r;
	__asm__ volatile("mfence" ::: "memory");
	m->mb_state = 2;
	return 1;
}

/* weak-хуки оригинального usbmsc.c (usbdisk.h) */
void usbdisk_create(usbdev_t *dev)
{
	usbmsc_inst_t *inst = MSC_INST(dev);
	if (!inst) return;
	/* inst->data мог остаться мусором от malloc (libpayload его не
	 * инициализирует) - истина про созданные диски это реестр g_mscs. */
	for (ud_msc_t *e = g_mscs; e; e = e->next)
		if (e->dev == dev) return;
	if (inst->data) {
		kprintf(0, "[xhci] MSC слот %d: inst->data занят чужим (%p), перезаписываю\r\n",
			dev->address, inst->data);
	}
	if (!inst->blocksize || !inst->numblocks) {
		kprintf(0, "[xhci] MSC слот %d: геометрия ещё неизвестна, диск не создан\r\n",
			dev->address);
		return;
	}
	ud_msc_t *m = (ud_msc_t *)malloc(sizeof(*m));
	if (!m) {
		kprintf(0, "[xhci] MSC слот %d: нет памяти под блок-диск\r\n",
			dev->address);
		return;
	}
	memset(m, 0, sizeof(*m));
	m->dev = dev;
	m->inst = inst;
	stbsp_snprintf(m->model, sizeof(m->model), "USB-MSC %04x:%04x",
		       dev->descriptor ? dev->descriptor->idVendor : 0,
		       dev->descriptor ? dev->descriptor->idProduct : 0);
	inst->data = m; /* поле для потребителя - usbmsc его не трогает */
	m->disk = disk_register(DISK_TYPE_USB, NULL, m->model,
				inst->numblocks, inst->blocksize,
				&g_ud_msc_ops, m);
	if (!m->disk)
		kprintf(0, "[xhci] MSC слот %d: disk_register не удался\r\n",
			dev->address);
	m->next = g_mscs;
	g_mscs = m;
	kprintf(0, "[xhci] MSC слот %d: %s, блоков %u по %u\r\n",
		dev->address, m->model, inst->numblocks, inst->blocksize);
}

void usbdisk_remove(usbdev_t *dev)
{
	usbmsc_inst_t *inst = MSC_INST(dev);
	if (!inst || !inst->data) return;
	ud_msc_t *m = (ud_msc_t *)inst->data;
	inst->data = NULL;
	m->dead = 1;
	if (m->disk) {
		disk_unregister(m->disk);
		m->disk = NULL;
	}
	/* если чужой поток ждёт mailbox - разбудить ошибкой.
	   Структуру не освобождаем: поток мог только проснуться. */
	if (m->mb_state == 3) {
		for (int t = 0; t < 50 && m->mb_state == 3; ++t)
			sched_sleep_ms(1);
	}
	if (m->mb_state == 1) {
		m->mb_result = -1;
		__asm__ volatile("mfence" ::: "memory");
		m->mb_state = 2;
	}
	ud_msc_t **pp = &g_mscs;
	while (*pp) {
		if (*pp == m) { *pp = m->next; break; }
		pp = &(*pp)->next;
	}
	kprintf(0, "[xhci] MSC слот %d: отключён\r\n", dev->address);
}

/* --- поток контроллеров --- */

#define UD_MAX_HC 4
static hci_t *g_ctrls[UD_MAX_HC];
static int g_nctrl;

/* Запросы от rescan-потока drvm (PCI hotplug): detach/remove контроллера
 * и пересканирование новых. Исполняются только на потоке владельца. */
static volatile uint32_t g_detach_pcidev;
static volatile int      g_detach_pending;
static volatile int      g_rescan_pending;

static void ud_scan_controllers(void)
{
	extern device_t drvs[DRV_DEVICES_MAX_COUNT];
	for (int i = 0; i < DRV_DEVICES_MAX_COUNT && g_nctrl < UD_MAX_HC; ++i) {
		device_t *d = &drvs[i];
		if (d->bus != BUS_PCI) continue;
		if (!(d->class_code == 0x0C && d->subclass == 0x03 && d->prog_if == 0x30))
			continue;
		pcidev_t want = PCI_DEV(d->bus_num, d->slot, d->func);
		bool have = false;
		for (int j = 0; j < g_nctrl; j++) {
			if (g_ctrls[j] && g_ctrls[j]->pcidev == want) { have = true; break; }
		}
		if (have) continue;
		uint64_t bar = pci_bar_address(d, 0);
		if (!bar || (d->bars[0] & 1)) {
			kprintf(0, "[xhci] %02x:%02x.%x: непригодный BAR0\r\n",
				d->bus_num, d->slot, d->func);
			continue;
		}
		/* 64-битный BAR0 - норма: pci_bar_address уже собрал адрес из
		 * двух слов. Старшее слово bars[1] отбрасывать нельзя, иначе
		 * контроллеры с BAR выше 4 ГиБ (00:14.0 на TUF) не поднимались. */
		kprintf(0, "[xhci] контроллер %02x:%02x.%x BAR0=0x%llx\r\n",
			d->bus_num, d->slot, d->func, (unsigned long long)bar);
		if (!ud_osl_map_mmio(bar, 0x100000)) {
			kprintf(0, "[xhci] контроллер %02x:%02x.%x: MMIO не смаппился\r\n",
				d->bus_num, d->slot, d->func);
			continue;
		}
		hci_t *c = usb_add_mmio_hc(XHCI, (void *)(uintptr_t)bar);
		if (!c) {
			kprintf(0, "[xhci] контроллер %02x:%02x.%x: init не удался\r\n",
				d->bus_num, d->slot, d->func);
			continue;
		}
		c->pcidev = PCI_DEV(d->bus_num, d->slot, d->func);
		g_ctrls[g_nctrl++] = c;
	}
}

static void xhci_thread(void *arg)
{
	(void)arg;
	thread_t *cur = sched_get_current();
	if (cur) ud_osl_set_owner(cur->tid);

	ud_scan_controllers();
	kprintf(0, "[xhci] поток: контроллеров %d\r\n", g_nctrl);

	for (;;) {
		if (g_detach_pending) {
			g_detach_pending = 0;
			__sync_synchronize();
			for (int i = 0; i < g_nctrl; i++) {
				if (g_ctrls[i] && g_ctrls[i]->pcidev == g_detach_pcidev) {
					hci_t *c = g_ctrls[i];
					for (int j = i + 1; j < g_nctrl; j++)
						g_ctrls[j - 1] = g_ctrls[j];
					g_nctrl--;
					kprintf(0, "[xhci] detach контроллера pcidev=0x%08x\r\n",
						(unsigned)g_detach_pcidev);
					/* сносит дерево устройств: MSC-диски снимутся через
					   хук usbdisk_remove, HID - через destroy_poll */
					detach_controller(c);
					break;
				}
			}
		}
		if (g_rescan_pending) {
			g_rescan_pending = 0;
			ud_scan_controllers();
		}
		/* оригинальный поллинг: хабы (hotplug/coldplug/reset),
		   HID-отчёты, MSC poll - всё внутри libpayload */
		usb_poll();

		int worked = 0;
		for (ud_msc_t *m = g_mscs; m; m = m->next) {
			if (m->mb_state == 1) {
				ud_msc_service(m);
				worked = 1;
			}
		}
		if (!worked) sched_sleep_ms(1);
	}
}

/* ===================================================================== */
/*  Регистрация драйвера в drvm                                           */
/* ===================================================================== */

static int ud_xhci_probe(device_t *dev)
{
	(void)dev;
	return 0;   /* вся работа - в потоке xhci_thread (длинные ожидания) */
}

static int ud_xhci_start(device_t *dev)
{
	(void)dev;
	g_rescan_pending = 1;   /* контроллер мог появиться после первого скана */
	return 0;
}

static void ud_xhci_remove(device_t *dev)
{
	kprintf(0, "[xhci] контроллер %02x:%02x.%x удалён (PCI), detach в потоке владельца\r\n",
		dev->bus_num, dev->slot, dev->func);
	g_detach_pcidev = PCI_DEV(dev->bus_num, dev->slot, dev->func);
	__sync_synchronize();
	g_detach_pending = 1;
}

static const struct driver_ops g_xhci_ops = {
	.probe = ud_xhci_probe,
	.start = ud_xhci_start,
	.stop = NULL,
	.remove = ud_xhci_remove,
};

static driver_t g_xhci_driver = {
	.name = "xhci",
	.vendor_id = 0,
	.product_id = 0,
	.class_code = 0x0C,
	.subclass = 0x03,
	.prog_if = 0x30,
	.bus = BUS_PCI,
	.type = DEV_TYPE_XHCI,
	.ops = &g_xhci_ops,
};

void xhci_driver_register(void)
{
	register_driver(&g_xhci_driver);
	sched_spawn(xhci_thread, NULL, 0);
}
