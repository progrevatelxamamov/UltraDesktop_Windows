#include <stdint.h>
#include <stdbool.h>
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

    kprintf(0, "[net] Initializing lwIP stack...\n\r");

    /* 1. Стек инициализируется СТРОГО один раз */
    lwip_init();

    /* 2. Регистрируем драйверы в drvm */
    rtl8168_driver_register();
    /* Здесь можно добавить вызовы других сетевых карт:
     * e1000_driver_register();
     * virtio_net_driver_register();
     */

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