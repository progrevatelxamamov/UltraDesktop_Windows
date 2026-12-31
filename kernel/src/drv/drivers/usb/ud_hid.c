/*
 * HID class-драйвер для USB-стека libpayload (точка входа usb_hid_init -
 * её вызывает оригинальный set_address из usb.c при CONFIG(LP_USB_HID)=1).
 *
 * Почему не оригинальный usbhid.c: он кормит консоль libpayload
 * (getchar/keycodes), мышей не поддерживает и теряет raw usage -
 * нашему inoutservice нужны события EV_KEY/EV_REL. Поэтому здесь:
 * boot-протокол + generic report-descriptor парсер (перенос из прежнего
 * монолитного драйвера), события - в inoutservice, LED - через mailbox
 * в этот же поток (poll вызывается оригинальным usb_poll()).
 */
#include <libpayload.h>
#include <usb/usb.h>
#include <services/inoutservice.h>

static int ud_ctrl(usbdev_t *dev, u8 reqtype, u8 req, u16 value, u16 index,
		   u16 len, void *data)
{
	dev_req_t r;
	r.bmRequestType = reqtype;
	r.bRequest = req;
	r.wValue = value;
	r.wIndex = index;
	r.wLength = len;
	direction_t dir = (reqtype & 0x80) ? IN : OUT;
	return dev->controller->control(dev, dir, (int)sizeof(r), &r, (int)len,
					(u8 *)data);
}

/* GET_DESCRIPTOR(report) с настоящим wIndex = номер интерфейса.
   get_descriptor() из libpayload жёстко ставит wIndex=0: для iface 0 это
   безразлично, а на composite (клавиатура+мышь) фетчится чужой
   дескриптор - мышь классифицировалась клавиатурой. */
static int ud_hid_report_desc(usbdev_t *dev, int iface_num, u8 *buf, int len)
{
	for (int t = 0; t < 3; ++t) {
		int n = ud_ctrl(dev,
				gen_bmRequestType(device_to_host, class_type, iface_recp),
				0x22, (3 << 8) | 0, (u16)iface_num, (u16)len, buf);
		if (n > 0)
			return n;
	}
	return -1;
}

static uint16_t ud_hid_keycode(uint16_t u)
{
	static const uint16_t letters[26] = {
		30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38,
		50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44
	};
	if (u >= 0x04 && u <= 0x1D) return letters[u - 0x04];
	if (u >= 0x1E && u <= 0x26) return (uint16_t)(KEY_1 + (u - 0x1E));
	if (u >= 0x3A && u <= 0x43) return (uint16_t)(KEY_F1 + (u - 0x3A));
	if (u >= 0x59 && u <= 0x63) return (uint16_t)(KEY_KP1 + (u - 0x59));
	switch (u) {
	case 0x27: return KEY_0;
	case 0x28: return KEY_ENTER;
	case 0x29: return KEY_ESC;
	case 0x2A: return KEY_BACKSPACE;
	case 0x2B: return KEY_TAB;
	case 0x2C: return KEY_SPACE;
	case 0x2D: return KEY_MINUS;
	case 0x2E: return KEY_EQUAL;
	case 0x2F: return KEY_LEFTBRACE;
	case 0x30: return KEY_RIGHTBRACE;
	case 0x31: return KEY_BACKSLASH;
	case 0x33: return KEY_SEMICOLON;
	case 0x34: return KEY_APOSTROPHE;
	case 0x35: return KEY_GRAVE;
	case 0x36: return KEY_COMMA;
	case 0x37: return KEY_DOT;
	case 0x38: return KEY_SLASH;
	case 0x39: return KEY_CAPSLOCK;
	case 0x44: return KEY_F11;
	case 0x45: return KEY_F12;
	case 0x47: return KEY_SCROLLLOCK;
	case 0x49: return KEY_INSERT;
	case 0x4A: return KEY_HOME;
	case 0x4B: return KEY_PAGEUP;
	case 0x4C: return KEY_DELETE;
	case 0x4D: return KEY_END;
	case 0x4E: return KEY_PAGEDOWN;
	case 0x4F: return KEY_RIGHT;
	case 0x50: return KEY_LEFT;
	case 0x51: return KEY_DOWN;
	case 0x52: return KEY_UP;
	case 0x53: return KEY_NUMLOCK;
	case 0x54: return KEY_KPSLASH;
	case 0x55: return KEY_KPASTERISK;
	case 0x56: return KEY_KPMINUS;
	case 0x57: return KEY_KPPLUS;
	case 0x58: return KEY_KPENTER;
	case 0x64: return KEY_KP0;
	case 0x65: return KEY_KPDOT;
	case 0x67: return KEY_KPASTERISK;
	case 0xE0: return KEY_LEFTCTRL;
	case 0xE1: return KEY_LEFTSHIFT;
	case 0xE2: return KEY_LEFTALT;
	case 0xE3: return KEY_LEFTMETA;
	case 0xE4: return KEY_RIGHTCTRL;
	case 0xE5: return KEY_RIGHTSHIFT;
	case 0xE6: return KEY_RIGHTALT;
	case 0xE7: return KEY_RIGHTMETA;
	default: return 0;
	}
}

/* --- разбор report-дескриптора --- */

typedef struct {
	uint16_t page;
	uint16_t *usages;     /* по одному на элемент */
	uint32_t bitofs;
	uint8_t size;
	uint16_t count;
	uint8_t report_id;
	uint8_t is_var;
	int8_t is_signed;
} ud_hid_field_t;

typedef struct ud_hid {
	usbdev_t *dev;
	endpoint_t *ep;
	void *queue;
	int iface_num;
	int mouse;
	int boot;
	int has_id;
	int report_len;       /* байт с учётом report id */
	ud_hid_field_t *fields;
	int nfields;
	inout_device_t *inout;
	volatile int alive;
	volatile uint8_t led_pending;
	volatile int led_dirty;
	uint8_t led_sent;
	/* предыдущее состояние для диффа */
	uint16_t prev_usages[64];
	int nprev;
	uint8_t prev_mods;
	uint8_t prev_keys[6];
	uint8_t prev_btns;
	int seen_report;
	struct ud_hid *next;
} ud_hid_t;

static ud_hid_t *g_hids;

static int ud_hid_getbits(const u8 *rep, uint32_t bitofs, int size)
{
	uint32_t v = 0;
	for (int i = 0; i < size && i < 32; ++i) {
		uint32_t bit = bitofs + (uint32_t)i;
		if (rep[bit >> 3] & (1u << (bit & 7))) v |= (1u << i);
	}
	return (int)v;
}

static int32_t ud_hid_getbits_signed(const u8 *rep, uint32_t bitofs, int size)
{
	int32_t v = ud_hid_getbits(rep, bitofs, size);
	if (size > 0 && size < 32 && (v & (1 << (size - 1))))
		v -= (1 << size);
	return v;
}

static int32_t ud_hid_signext(uint32_t v, int nbytes)
{
	int bits = nbytes * 8;
	if (bits > 0 && bits < 32 && (v & (1u << (bits - 1))))
		return (int32_t)v - (int32_t)(1u << bits);
	return (int32_t)v;
}

static int ud_hid_parse_report_desc(ud_hid_t *h, const u8 *desc, int len)
{
	static uint32_t offsets[256];
	memset(offsets, 0, sizeof(offsets));
	uint16_t usage_page = 0;
	int32_t log_min = 0;
	uint32_t report_size = 0, report_count = 0;
	int cur_id = 0;
	uint16_t local_usages[256];
	int nlocal = 0;
	uint16_t usage_min = 0;
	int has_umin = 0;

	ud_hid_field_t *fields = NULL;
	int nfields = 0, cap = 0;

	int i = 0;
	while (i < len) {
		u8 b = desc[i++];
		int szcode = b & 3;
		int nbytes = (szcode == 3) ? 4 : szcode;
		int tag = (b >> 4) & 0xF;
		int typ = (b >> 2) & 3;
		if (i + nbytes > len) break;
		uint32_t val = 0;
		for (int k = 0; k < nbytes; ++k) val |= (uint32_t)desc[i + k] << (8 * k);
		i += nbytes;

		if (typ == 1) {           /* global */
			switch (tag) {
			case 0: usage_page = (uint16_t)val; break;
			case 1: log_min = ud_hid_signext(val, nbytes); break;
			case 7: report_size = val; break;
			case 8: cur_id = (int)val; if (cur_id) h->has_id = 1; break;
			case 9: report_count = val; break;
			default: break;
			}
		} else if (typ == 2) {    /* local */
			switch (tag) {
			case 0:
				if (nlocal < 256) local_usages[nlocal++] = (uint16_t)val;
				break;
			case 1: usage_min = (uint16_t)val; has_umin = 1; break;
			case 2: break;
			default: break;
			}
		} else if (typ == 0) {    /* main */
			if (tag == 8) {       /* Input */
				if (report_size && report_count) {
					if (nfields >= cap) {
						int ncap = cap ? cap * 2 : 16;
						ud_hid_field_t *nf =
							(ud_hid_field_t *)malloc((size_t)ncap * sizeof(*nf));
						if (!nf) break;
						if (fields) {
							memcpy(nf, fields, (size_t)nfields * sizeof(*nf));
							free(fields);
						}
						fields = nf;
						cap = ncap;
					}
					ud_hid_field_t *f = &fields[nfields++];
					memset(f, 0, sizeof(*f));
					f->page = usage_page;
					f->size = (uint8_t)report_size;
					f->count = (uint16_t)report_count;
					f->report_id = (uint8_t)cur_id;
					f->is_var = (val & 0x02) ? 1 : 0;
					f->is_signed = (log_min < 0) ? 1 : 0;
					f->bitofs = offsets[cur_id & 255];
					f->usages = (uint16_t *)malloc(
						(size_t)report_count * sizeof(uint16_t));
					for (uint32_t u = 0; u < report_count; ++u) {
						uint16_t us;
						if ((int)u < nlocal) us = local_usages[u];
						else if (has_umin) us = (uint16_t)(usage_min + u);
						else us = 0;
						if (f->usages) f->usages[u] = us;
					}
					offsets[cur_id & 255] += report_size * report_count;
				}
			}
			nlocal = 0;
			has_umin = 0;
		}
	}

	h->fields = fields;
	h->nfields = nfields;
	int maxbits = 0;
	for (int k = 0; k < 256; ++k)
		if ((int)offsets[k] > maxbits) maxbits = (int)offsets[k];
	int plen = (maxbits + 7) / 8;
	h->report_len = plen + (h->has_id ? 1 : 0);
	return plen > 0 ? 0 : -1;
}

static void ud_hid_free_fields(ud_hid_t *h)
{
	if (!h->fields) return;
	for (int i = 0; i < h->nfields; ++i) free(h->fields[i].usages);
	free(h->fields);
	h->fields = NULL;
	h->nfields = 0;
}

/* --- HID: LED broadcast ставит флаг, отправляет поток-владелец --- */

static int ud_hid_set_leds_cb(inout_device_t *dev, uint8_t leds)
{
	ud_hid_t *h = (ud_hid_t *)dev->priv;
	if (!h || !h->alive) return 0;
	h->led_pending = leds;
	__asm__ volatile("mfence" ::: "memory");
	h->led_dirty = 1;
	return 0;
}

/* --- HID: интерфейс из сырого конфигурационного дескриптора ----------- */
/* endpoints[] уже заполнил оригинальный парсер в usb.c (порядок = порядок
   дескрипторов, индекс 0 - EP0), здесь только связываем интерфейс->eps. */

typedef struct {
	int num, sub, prot;
	int ep_first, ep_count;
	int hid_report_len;
} ud_iface_t;

static int ud_hid_walk_config(usbdev_t *dev, ud_iface_t *ifaces, int max_ifaces)
{
	if (!dev->configuration) return 0;
	const u8 *cfg = (const u8 *)dev->configuration;
	int total = ((const configuration_descriptor_t *)cfg)->wTotalLength;
	if (total < 9 || total > 16384) total = 9;
	int n = 0;
	int ep_idx = 1; /* endpoints[0] - EP0 */
	ud_iface_t *cur = NULL;
	int off = 0;
	while (off + 2 <= total) {
		int dlen = cfg[off];
		int dtype = cfg[off + 1];
		if (dlen < 2) break;
		if (off + dlen > total) dlen = total - off;
		if (dtype == 4 && dlen >= 9) {          /* interface */
			cur = NULL;
			if (cfg[off + 5] == 3) {        /* bInterfaceClass == HID (off+4 - это bNumEndpoints!) */
				int num = cfg[off + 2];
				int dup = 0;
				for (int i = 0; i < n; ++i)
					if (ifaces[i].num == num) dup = 1;
				if (!dup && n < max_ifaces) {
					cur = &ifaces[n++];
					memset(cur, 0, sizeof(*cur));
					cur->num = num;
					cur->sub = cfg[off + 6];
					cur->prot = cfg[off + 7];
					cur->ep_first = ep_idx;
					cur->ep_count = 0;
				}
			}
		} else if (dtype == 0x21 && cur) {      /* HID descriptor */
			if (dlen >= 9)
				cur->hid_report_len = cfg[off + 7] | (cfg[off + 8] << 8);
		} else if (dtype == 5) {                /* endpoint */
			if (cur) cur->ep_count++;
			ep_idx++;
		}
		off += dlen;
	}
	return n;
}

/* Класс устройства по полям разобранного report descriptor'а:
 * 1 - мышь (есть Generic Desktop Mouse/X/Y), 0 - клавиатура (есть usage
 * Keyboard и никакой мыши), -1 - не понять (тогда решает iface->prot). */
static int ud_hid_fields_mouse(ud_hid_t *h)
{
	int mouse = 0, kbd = 0;
	for (int i = 0; i < h->nfields; ++i) {
		ud_hid_field_t *f = &h->fields[i];
		for (int u = 0; u < f->count; ++u) {
			uint16_t us = f->usages ? f->usages[u] : 0;
			if (f->page != 0x01) continue;
			if (us == 0x02 || us == 0x30 || us == 0x31) mouse = 1;
			if (us == 0x06) kbd = 1;
		}
	}
	if (mouse) return 1;
	if (kbd) return 0;
	return -1;
}

static void ud_hid_init_iface(usbdev_t *dev, ud_iface_t *iface)
{
	endpoint_t *ep = NULL;
	for (int i = iface->ep_first; i < iface->ep_first + iface->ep_count; ++i) {
		if (i < 0 || i >= dev->num_endp) continue;
		endpoint_t *e = &dev->endpoints[i];
		if (e->type == INTERRUPT && e->direction == IN) { ep = e; break; }
	}
	if (!ep) { /* фолбэк: первый interrupt IN на устройстве */
		for (int i = 1; i < dev->num_endp; ++i) {
			endpoint_t *e = &dev->endpoints[i];
			if (e->type == INTERRUPT && e->direction == IN) { ep = e; break; }
		}
	}
	if (!ep) {
		kprintf(0, "[xhci] слот %d: HID без interrupt IN\r\n", dev->address);
		return;
	}

	ud_hid_t *h = (ud_hid_t *)malloc(sizeof(*h));
	if (!h) return;
	memset(h, 0, sizeof(*h));
	h->dev = dev;
	h->ep = ep;
	h->iface_num = iface->num;
	h->led_sent = 0xFF;
	int hid_cls = -1; /* результат классификации по дескриптору (для лога) */

	if (iface->sub == 1) {
		/* bootable: сначала классификация по дескриптору (блок ниже),
		 * потом SET_PROTOCOL: в boot-режиме часть устройств столит
		 * GET_DESCRIPTOR(report), и мышь уезжала в клавиатуру по prot. */
		h->boot = 1;
		h->mouse = (iface->prot == 2);
		/* Класс уточняем по report descriptor'у: одним prot не угадать
		 * (prot==0 у интерфейсов с sub==1, composite-мыши) - мышь
		 * регистрировалась клавиатурой. Поля в boot-режиме не нужны. */
		{
			/* Размер адаптивно: обрезанный буфер = обрезанный дескриптор,
			 * mouse-usage в хвосте parse мог не увидеть. */
			int rlen = iface->hid_report_len;
			if (rlen <= 0 || rlen > 4096) rlen = 256;
			for (int attempt = 0; attempt < 2 && hid_cls < 0; ++attempt) {
				u8 *rdesc = (u8 *)malloc((size_t)rlen);
				if (!rdesc) break;
				int n = ud_hid_report_desc(dev, iface->num, rdesc, rlen);
				if (n > 0 && ud_hid_parse_report_desc(h, rdesc, n) == 0) {
					hid_cls = ud_hid_fields_mouse(h);
					ud_hid_free_fields(h);
				}
				kprintf(0, "[xhci] HID слот %d: report descriptor -> %d байт\r\n",
					dev->address, n);
				free(rdesc);
				if (n < rlen) break; /* дескриптор поместился целиком */
				rlen = 1024;         /* буфер был полон: возможно, обрезан */
			}
			kprintf(0, "[xhci] HID слот %d: boot-классификация по дескриптору cls=%d\r\n",
				dev->address, hid_cls);
			if (hid_cls >= 0)
				h->mouse = hid_cls;
			else if (iface->prot == 0 && ep->maxpacketsize >= 3 &&
				 ep->maxpacketsize <= 5)
				h->mouse = 1; /* последний резерв: boot-мыши шлют 3..5 байт, клавиатуры - 8 */
		}
		{
			int pr = ud_ctrl(dev,
				       gen_bmRequestType(host_to_device, class_type, iface_recp),
				       0x0B /* SET_PROTOCOL */, 0, (u16)iface->num, 0, NULL);
			kprintf(0, "[xhci] HID слот %d: SET_PROTOCOL(boot) -> %d\r\n", dev->address, pr);
		}
		h->report_len = h->mouse ? 5 : 8;
		if (ep->maxpacketsize > h->report_len) h->report_len = ep->maxpacketsize;
	} else {
		int rlen = iface->hid_report_len;
		if (rlen <= 0 || rlen > 4096) rlen = 256;
		u8 *rdesc = (u8 *)malloc((size_t)rlen);
		if (!rdesc) { free(h); return; }
		int n = ud_hid_report_desc(dev, iface->num, rdesc, rlen);
		kprintf(0, "[xhci] HID слот %d: report descriptor -> %d байт (запрошено %d)\r\n",
			dev->address, n, rlen);
		if (n <= 0) {
			free(rdesc);
			/* fallback: boot-режим */
			h->boot = 1;
			h->mouse = (iface->prot == 2);
			h->report_len = h->mouse ? 3 : 8;
			if (ep->maxpacketsize > h->report_len) h->report_len = ep->maxpacketsize;
		} else {
			if (ud_hid_parse_report_desc(h, rdesc, n) != 0) {
				/* парсинг не удался - пробуем boot-протокол */
				kprintf(0, "[xhci] HID слот %d: парсинг report descriptor не удался, fallback в boot\r\n",
					dev->address);
				free(rdesc);
				h->boot = 1;
				h->mouse = (iface->prot == 2);
				h->report_len = h->mouse ? 3 : 8;
				if (ep->maxpacketsize > h->report_len) h->report_len = ep->maxpacketsize;
				goto create_queue;
			}
			free(rdesc);
			kprintf(0, "[xhci] HID слот %d: generic, полей %d, отчёт %d байт\r\n",
				dev->address, h->nfields, h->report_len);
			{
				hid_cls = ud_hid_fields_mouse(h);
				if (hid_cls >= 0) h->mouse = hid_cls;
			}
			if (h->report_len < ep->maxpacketsize && ep->maxpacketsize <= 64)
				h->report_len = ep->maxpacketsize;
		}
	}

create_queue:
	{
		int reqsize = h->report_len;
		if (reqsize < ep->maxpacketsize) reqsize = ep->maxpacketsize;
		if (reqsize < 8) reqsize = 8;
		if (reqsize > 4096) reqsize = 4096;
		h->queue = dev->controller->create_intr_queue(ep, reqsize, 4, 0);
	}
	if (!h->queue) {
		kprintf(0, "[xhci] слот %d: intr-очередь HID не создана\r\n", dev->address);
		ud_hid_free_fields(h);
		free(h);
		return;
	}

	h->inout = inout_device_register(h->mouse ? INOUT_DEV_MOUSE : INOUT_DEV_KEYBOARD,
					 h->mouse ? "USB Mouse" : "USB HID Keyboard", h);
	kprintf(0, "[xhci] HID слот %d: inout регистрация -> %s\r\n",
		dev->address, h->inout ? "OK" : "FAIL");
	if (h->inout) h->inout->set_leds = ud_hid_set_leds_cb;
	h->alive = 1;
	h->next = g_hids;
	g_hids = h;
	kprintf(0, "[xhci] HID слот %d: %s, %s, отчёт %d байт, sub %d prot %d cls %d\r\n",
		dev->address, h->mouse ? "мышь" : "клавиатура",
		h->boot ? "boot" : "generic", h->report_len, iface->sub, iface->prot, hid_cls);
}

static void ud_hid_destroy_for(usbdev_t *dev)
{
	ud_hid_t **pp = &g_hids;
	while (*pp) {
		ud_hid_t *h = *pp;
		if (h->dev == dev) {
			*pp = h->next;
			h->alive = 0;
			if (h->inout) {
				inout_device_unregister(h->inout);
				h->inout = NULL;
			}
			if (h->queue) {
				dev->controller->destroy_intr_queue(h->ep, h->queue);
				h->queue = NULL;
			}
			ud_hid_free_fields(h);
			free(h);
		} else {
			pp = &h->next;
		}
	}
}

/* --- HID: обработка отчётов --- */

static void ud_hid_emit_key(ud_hid_t *h, uint16_t usage, int down)
{
	uint16_t code = ud_hid_keycode(usage);
	if (code) inout_push_event(h->inout, EV_KEY, code, down ? 1 : 0);
}

static void ud_hid_boot_keyboard(ud_hid_t *h, const u8 *r)
{
	uint8_t mods = r[0];
	for (int i = 0; i < 8; ++i) {
		int now = (mods >> i) & 1;
		int was = (h->prev_mods >> i) & 1;
		if (now != was) ud_hid_emit_key(h, (uint16_t)(0xE0 + i), now);
	}
	h->prev_mods = mods;
	for (int i = 0; i < 6; ++i) {
		uint8_t u = r[2 + i];
		if (u < 4) continue;
		int seen = 0;
		for (int j = 0; j < 6; ++j)
			if (h->prev_keys[j] == u) seen = 1;
		if (!seen) ud_hid_emit_key(h, u, 1);
	}
	for (int j = 0; j < 6; ++j) {
		uint8_t u = h->prev_keys[j];
		if (u < 4) continue;
		int seen = 0;
		for (int i = 0; i < 6; ++i)
			if (r[2 + i] == u) seen = 1;
		if (!seen) ud_hid_emit_key(h, u, 0);
	}
	memcpy(h->prev_keys, r + 2, 6);
	inout_push_event(h->inout, EV_SYN, SYN_REPORT, 0);
}

static void ud_hid_boot_mouse(ud_hid_t *h, const u8 *r)
{
	static const uint16_t btns[3] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE };
	uint8_t b = r[0] & 7;
	for (int i = 0; i < 3; ++i) {
		int now = (b >> i) & 1;
		int was = (h->prev_btns >> i) & 1;
		if (now != was) inout_push_event(h->inout, EV_KEY, btns[i], now ? 1 : 0);
	}
	h->prev_btns = b;
	int8_t x = (int8_t)r[1];
	int8_t y = (int8_t)r[2];
	int8_t w = (h->report_len >= 4) ? (int8_t)r[3] : 0;
	if (x) inout_push_event(h->inout, EV_REL, REL_X, x);
	if (y) inout_push_event(h->inout, EV_REL, REL_Y, y);
	if (w) inout_push_event(h->inout, EV_REL, REL_WHEEL, w);
	inout_push_event(h->inout, EV_SYN, SYN_REPORT, 0);
}

static void ud_hid_generic_report(ud_hid_t *h, const u8 *r)
{
	const u8 *p = r;
	int id = 0;
	if (h->has_id) { id = r[0]; p = r + 1; }

	uint16_t now_usages[64];
	int nnow = 0;
	uint8_t btns = 0;
	int32_t relx = 0, rely = 0, wheel = 0;
	int hasx = 0, hasy = 0, hasw = 0;

	for (int i = 0; i < h->nfields; ++i) {
		ud_hid_field_t *f = &h->fields[i];
		if (h->has_id && f->report_id != id) continue;
		if (f->is_var) {
			for (int u = 0; u < f->count; ++u) {
				uint16_t us = f->usages ? f->usages[u] : 0;
				if (f->page == 0x07) {
					int bit = ud_hid_getbits(p, f->bitofs + (uint32_t)u * f->size, f->size);
					if (bit && us >= 4 && nnow < 64) now_usages[nnow++] = us;
				} else if (f->page == 0x09) {
					int bit = ud_hid_getbits(p, f->bitofs + (uint32_t)u * f->size, f->size);
					if (bit && us >= 1 && us <= 8) btns |= (uint8_t)(1u << (us - 1));
				} else if (f->page == 0x01) {
					int32_t v = f->is_signed
						? ud_hid_getbits_signed(p, f->bitofs + (uint32_t)u * f->size, f->size)
						: ud_hid_getbits(p, f->bitofs + (uint32_t)u * f->size, f->size);
					if (us == 0x30) { relx += v; hasx = 1; }
					else if (us == 0x31) { rely += v; hasy = 1; }
					else if (us == 0x38) { wheel += v; hasw = 1; }
				}
			}
		} else {
			/* array: значения - сами usage (страница 7) */
			for (int u = 0; u < f->count; ++u) {
				int v = ud_hid_getbits(p, f->bitofs + (uint32_t)u * f->size, f->size);
				if (v >= 4 && f->page == 0x07 && nnow < 64)
					now_usages[nnow++] = (uint16_t)v;
			}
		}
	}

	static const uint16_t btn_codes[5] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA };
	for (int i = 0; i < 5; ++i) {
		int now = (btns >> i) & 1;
		int was = (h->prev_btns >> i) & 1;
		if (now != was) inout_push_event(h->inout, EV_KEY, btn_codes[i], now ? 1 : 0);
	}
	h->prev_btns = btns;

	for (int i = 0; i < nnow; ++i) {
		int seen = 0;
		for (int j = 0; j < h->nprev; ++j)
			if (h->prev_usages[j] == now_usages[i]) seen = 1;
		if (!seen) ud_hid_emit_key(h, now_usages[i], 1);
	}
	for (int j = 0; j < h->nprev; ++j) {
		int seen = 0;
		for (int i = 0; i < nnow; ++i)
			if (now_usages[i] == h->prev_usages[j]) seen = 1;
		if (!seen) ud_hid_emit_key(h, h->prev_usages[j], 0);
	}
	memcpy(h->prev_usages, now_usages, (size_t)nnow * sizeof(uint16_t));
	h->nprev = nnow;

	if (hasx && relx) inout_push_event(h->inout, EV_REL, REL_X, relx);
	if (hasy && rely) inout_push_event(h->inout, EV_REL, REL_Y, rely);
	if (hasw && wheel) inout_push_event(h->inout, EV_REL, REL_WHEEL, wheel);
	inout_push_event(h->inout, EV_SYN, SYN_REPORT, 0);
}

static void ud_hid_poll_one(ud_hid_t *h)
{
	if (!h->queue || !h->inout) return;
	u8 *data;
	while ((data = h->dev->controller->poll_intr_queue(h->queue)) != NULL) {
		if (!h->seen_report) {
			h->seen_report = 1;
			kprintf(0, "[xhci] HID слот %d: первый отчёт получен\r\n", h->dev->address);
		}
		u8 buf[256];
		int len = h->report_len;
		if (len > 256) len = 256;
		memcpy(buf, data, (size_t)len);
		if (h->boot) {
			if (h->mouse) ud_hid_boot_mouse(h, buf);
			else ud_hid_boot_keyboard(h, buf);
		} else {
			ud_hid_generic_report(h, buf);
		}
	}
}

static void ud_hid_leds_service(ud_hid_t *h)
{
	if (!h->led_dirty) return;
	if (h->mouse) { h->led_dirty = 0; return; } /* мыши LED не шлём */
	uint8_t leds = h->led_pending;
	uint8_t v = 0;
	if (leds & INOUT_MOD_NUMLOCK) v |= 0x01;
	if (leds & INOUT_MOD_CAPSLOCK) v |= 0x02;
	if (leds & INOUT_MOD_SCROLLLOCK) v |= 0x04;
	if (v == h->led_sent) { h->led_dirty = 0; return; }
	int r = ud_ctrl(h->dev,
			gen_bmRequestType(host_to_device, class_type, iface_recp),
			0x09 /* SET_REPORT */, (2 << 8), (u16)h->iface_num, 1, &v);
	if (r >= 0) h->led_sent = v;
	h->led_dirty = 0;
}

/* --- точки входа оригинального ядра (usb.c set_address диспетч) ------- */

static void ud_hid_poll_dev(usbdev_t *dev)
{
	for (ud_hid_t *h = g_hids; h; h = h->next) {
		if (h->dev == dev) {
			ud_hid_poll_one(h);
			ud_hid_leds_service(h);
		}
	}
}

static void ud_hid_destroy_dev(usbdev_t *dev)
{
	ud_hid_destroy_for(dev);
}

void usb_hid_init(usbdev_t *dev)
{
	ud_iface_t ifaces[8];
	int n = ud_hid_walk_config(dev, ifaces, 8);
	kprintf(0, "[xhci] HID слот %d: HID-интерфейсов в конфиге: %d\r\n",
		dev->address, n);
	if (n == 0) {
		/* диспетч по классу сказал HID, а интерфейсов не видно:
		   фолбэк - первый interrupt IN как boot-клавиатура */
		ud_iface_t fb;
		memset(&fb, 0, sizeof(fb));
		fb.num = 0;
		fb.sub = 1;
		fb.prot = 1;
		fb.ep_first = 1;
		fb.ep_count = dev->num_endp > 1 ? dev->num_endp - 1 : 0;
		ud_hid_init_iface(dev, &fb);
	} else {
		for (int i = 0; i < n; ++i)
			ud_hid_init_iface(dev, &ifaces[i]);
	}
	dev->poll = ud_hid_poll_dev;
	dev->destroy = ud_hid_destroy_dev;
}
