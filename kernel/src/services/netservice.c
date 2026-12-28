#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <stb.h>
#include <scheduler/scheduler.h>

/* Заголовочные файлы lwIP */
#include <lwip/init.h>
#include <lwip/netif.h>
#include <lwip/dhcp.h>
#include <lwip/timeouts.h>
#include <lwip/ip4_addr.h>

/* Драйверы сетевых карт */
#include <drv/drivers/rtl8168.h>
#include <netif/ethernet.h>
#include <netif/etharp.h>

/* Структура для отслеживания состояния интерфейса */
#define MAX_TRACKED_NETIFS 16

typedef struct {
    struct netif *nif;
    bool dhcp_started;
    bool ip_announced;
    uint32_t last_ip;
} netif_tracker_t;

static netif_tracker_t s_trackers[MAX_TRACKED_NETIFS];

/* Найти или зарегистрировать трекер для интерфейса */
static netif_tracker_t *get_tracker(struct netif *nif) {
    /* 1. Ищем уже существующий */
    for (int i = 0; i < MAX_TRACKED_NETIFS; i++) {
        if (s_trackers[i].nif == nif) {
            return &s_trackers[i];
        }
    }
    /* 2. Занимаем свободный слот */
    for (int i = 0; i < MAX_TRACKED_NETIFS; i++) {
        if (s_trackers[i].nif == NULL) {
            s_trackers[i].nif = nif;
            s_trackers[i].dhcp_started = false;
            s_trackers[i].ip_announced = false;
            s_trackers[i].last_ip = 0;
            return &s_trackers[i];
        }
    }
    return NULL;
}

/* ========================================================================= */
/*                          ГЛАВНЫЙ СЕТЕВОЙ ДИСПЕТЧЕР                        */
/* ========================================================================= */

void net_thread(void *arg) {
    (void)arg;

    kprintf(0, "[net] Network daemon started. Monitoring interfaces...\n\r");

    uint32_t tick_counter = 0;

    while (1) {
        /* ----------------------------------------------------------------- */
        /* Шаг 1: Аппаратный сбор входящих пакетов со всех карт             */
        /* ----------------------------------------------------------------- */
        rtl8168_poll_all();

        /* ----------------------------------------------------------------- */
        /* Шаг 2: Мониторинг и горячее подключение интерфейсов             */
        /* ----------------------------------------------------------------- */
        for (struct netif *cur = netif_list; cur != NULL; cur = cur->next) {
            netif_tracker_t *tr = get_tracker(cur);
            if (!tr) continue;

            /* Если интерфейс только что появился и DHCP еще не запускался */
            if (!tr->dhcp_started) {
                kprintf(0, "[net] Discovered new interface '%c%c%d' (MAC: %02x:%02x:%02x:%02x:%02x:%02x)\n\r",
                        cur->name[0], cur->name[1], cur->num,
                        cur->hwaddr[0], cur->hwaddr[1], cur->hwaddr[2],
                        cur->hwaddr[3], cur->hwaddr[4], cur->hwaddr[5]);

                /* Поднимаем интерфейс, если драйвер этого не сделал */
                if (!netif_is_up(cur)) {
                    netif_set_up(cur);
                }

                /* Назначаем дефолтным, если текущего нет */
                if (netif_default == NULL) {
                    netif_set_default(cur);
                    kprintf(0, "[net] '%c%c%d' set as default route interface.\n\r",
                            cur->name[0], cur->name[1], cur->num);
                }

                /* Запускаем DHCP согласование */
                kprintf(0, "[net] Starting DHCP on '%c%c%d'...\n\r",
                        cur->name[0], cur->name[1], cur->num);
                dhcp_start(cur);
                tr->dhcp_started = true;
            }

            /* Проверяем, присвоен ли IP-адрес по DHCP */
            if (dhcp_supplied_address(cur)) {
                uint32_t current_ip = ip4_addr_get_u32(netif_ip4_addr(cur));

                /* Выводим конфигурацию при первом получении или изменении IP */
                if (!tr->ip_announced || tr->last_ip != current_ip) {
                    char ip_str[16], mask_str[16], gw_str[16];
                    ip4addr_ntoa_r(netif_ip4_addr(cur), ip_str, sizeof(ip_str));
                    ip4addr_ntoa_r(netif_ip4_netmask(cur), mask_str, sizeof(mask_str));
                    ip4addr_ntoa_r(netif_ip4_gw(cur), gw_str, sizeof(gw_str));

                    kprintf(0, "\n\r================ NETWORK UP =================\n\r");
                    kprintf(0, " Interface: %c%c%d\n\r", cur->name[0], cur->name[1], cur->num);
                    kprintf(0, " IP Address: %s\n\r", ip_str);
                    kprintf(0, " Netmask:    %s\n\r", mask_str);
                    kprintf(0, " Gateway:    %s\n\r", gw_str);
                    kprintf(0, "=============================================\n\r\n\r");

                    tr->ip_announced = true;
                    tr->last_ip = current_ip;
                }
            } else {
                /* Если линк пропал или аренда истекла */
                if (tr->ip_announced && !netif_is_link_up(cur)) {
                    tr->ip_announced = false;
                    tr->last_ip = 0;
                    kprintf(0, "[net] Link lost on '%c%c%d'. Waiting for carrier...\n\r",
                            cur->name[0], cur->name[1], cur->num);
                }
            }
        }

        /* ----------------------------------------------------------------- */
        /* Шаг 3: Периодические системные таймеры lwIP                      */
        /* ----------------------------------------------------------------- */
        /* Вызов таймеров обязателен для работы повторов DHCP, ARP и TCP */
        sys_check_timeouts();

        /* Раз в ~1 секунду опрашиваем физический линк сетевых карт */
        if (++tick_counter % 1000 == 0) {
            rtl8168_tick_all();
        }

        /* Уступаем квант времени планировщику */
        sched_yield();
    }
}
#define TAP_MAX_INTERFACES 4
#define TAP_QUEUE_PACKETS 8
#define TAP_MAX_FRAME 2048

typedef struct {
    uint16_t len;
    uint8_t data[TAP_MAX_FRAME];
} tap_packet_t;

typedef struct {
    bool used;
    char name[16];
    struct netif *nif;
    tap_packet_t in_q[TAP_QUEUE_PACKETS];
    volatile int in_head;
    volatile int in_tail;
    volatile int in_count;
    tap_packet_t out_q[TAP_QUEUE_PACKETS];
    volatile int out_head;
    volatile int out_tail;
    volatile int out_count;
} tap_interface_t;

static tap_interface_t s_taps[TAP_MAX_INTERFACES];
static bool s_tap_init_done;

static err_t tap_link_output(struct netif *nif, struct pbuf *p) {
    tap_interface_t *tap = (tap_interface_t *)nif->state;
    if (!tap)
        return ERR_IF;
    tap_packet_t *pkt = &tap->out_q[tap->out_tail];
    if (tap->out_count >= TAP_QUEUE_PACKETS)
        return ERR_BUF;
    uint16_t len = 0;
    struct pbuf *q = p;
    while (q) {
        uint16_t chunk = q->len;
        if (chunk > TAP_MAX_FRAME - len)
            chunk = TAP_MAX_FRAME - len;
        memcpy(pkt->data + len, q->payload, chunk);
        len += chunk;
        q = q->next;
    }
    pkt->len = len;
    tap->out_tail = (tap->out_tail + 1) % TAP_QUEUE_PACKETS;
    tap->out_count++;
    return ERR_OK;
}

static err_t tap_init(struct netif *nif) {
    nif->mtu = 1500;
    nif->hwaddr_len = 6;
    /* У lwIP имя интерфейса — ровно 2 символа без NUL, NUL писать некуда. */
    nif->name[0] = 't';
    nif->name[1] = 'a';
    nif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHERNET;
    nif->output = etharp_output;
    return ERR_OK;
}

static void tap_ensure_init(void) {
    if (s_tap_init_done)
        return;
    s_tap_init_done = true;
    char want[][4] = {"tap", "tun"};
    for (int w = 0; w < 2; w++) {
        for (int i = 0; i < TAP_MAX_INTERFACES; i++) {
            tap_interface_t *t = &s_taps[i];
            if (t->used)
                continue;
            t->used = true;
            snprintf(t->name, sizeof(t->name), "%s%d", want[w], i);
            t->in_head = t->in_tail = t->in_count = 0;
            t->out_head = t->out_tail = t->out_count = 0;
            struct netif *nif = calloc(1, sizeof(struct netif));
            if (!nif) {
                t->used = false;
                continue;
            }
            t->nif = nif;
            ip4_addr_t zero_ip, zero_mask, zero_gw;
            ip4_addr_set_zero(&zero_ip);
            ip4_addr_set_zero(&zero_mask);
            ip4_addr_set_zero(&zero_gw);
            nif->linkoutput = tap_link_output;
            netif_add(nif, &zero_ip, &zero_mask, &zero_gw, t, tap_init, ethernet_input);
            netif_set_up(nif);
            break;
        }
    }
}

static tap_interface_t *tap_find(const char *name) {
    tap_ensure_init();
    for (int i = 0; i < TAP_MAX_INTERFACES; i++) {
        if (s_taps[i].used && !strcmp(s_taps[i].name, name))
            return &s_taps[i];
    }
    return NULL;
}

int net_tap_names(char names[][16], int max) {
    tap_ensure_init();
    int n = 0;
    for (int i = 0; i < TAP_MAX_INTERFACES && n < max; i++) {
        if (s_taps[i].used) {
            strncpy(names[n], s_taps[i].name, 15);
            names[n][15] = 0;
            n++;
        }
    }
    return n;
}

int net_tap_read(const char *name, void *buf, size_t len) {
    tap_interface_t *tap = tap_find(name);
    if (!tap)
        return -19;
    if (tap->out_count == 0)
        return -11;
    tap_packet_t *pkt = &tap->out_q[tap->out_head];
    size_t n = pkt->len < len ? pkt->len : len;
    memcpy(buf, pkt->data, n);
    tap->out_head = (tap->out_head + 1) % TAP_QUEUE_PACKETS;
    tap->out_count--;
    return (int)n;
}

int net_tap_write(const char *name, const void *buf, size_t len) {
    tap_interface_t *tap = tap_find(name);
    if (!tap)
        return -19;
    if (len > TAP_MAX_FRAME)
        return -90;
    if (tap->in_count >= TAP_QUEUE_PACKETS)
        return -11;
    tap_packet_t *pkt = &tap->in_q[tap->in_tail];
    memcpy(pkt->data, buf, len);
    pkt->len = (uint16_t)len;
    tap->in_tail = (tap->in_tail + 1) % TAP_QUEUE_PACKETS;
    tap->in_count++;
    if (tap->nif && tap->nif->input) {
        struct pbuf *p = pbuf_alloc(PBUF_RAW, (uint16_t)len, PBUF_RAM);
        if (p) {
            memcpy(p->payload, buf, len);
            tap->nif->input(p, tap->nif);
        }
    }
    return (int)len;
}
