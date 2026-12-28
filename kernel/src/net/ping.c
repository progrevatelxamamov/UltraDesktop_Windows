#include "net/ping.h"
#include <stb.h>
#include <scheduler/scheduler.h>

/* Заголовочные файлы lwIP */
#include <lwip/raw.h>
#include <lwip/icmp.h>
#include <lwip/dns.h>
#include <lwip/ip4_addr.h>
#include <lwip/inet_chksum.h>
#include <lwip/timeouts.h>

#define PING_DATA_SIZE      32
#define PING_ID             0xA420
#define PING_TIMEOUT_MS     1000
#define DNS_TIMEOUT_MS      5000

/* Внешняя функция печати на все дисплеи из kterm */
extern void all_displays_kprint(const char *fmt, ...);
extern u32_t sys_now(void);

/* Контекст сессии ping */
typedef struct {
    uint16_t seq_num;
    uint32_t time_sent;
    bool     got_reply;
    uint8_t  ttl;
    uint32_t rtt_ms;
} ping_session_t;

static volatile ping_session_t s_session;

/* Вспомогательная задержка с передачей кванта планировщику */
static void delay_ms(uint32_t ms) {
    uint32_t start = sys_now();
    while (sys_now() - start < ms) {
        sched_yield();
    }
}

/* ========================================================================= */
/*                                DNS RESOLVER                               */
/* ========================================================================= */

static volatile bool s_dns_done = false;
static ip_addr_t     s_resolved_ip;

static void uos_dns_found_callback(const char *name, const ip_addr_t *ipaddr, void *arg) {
    (void)name;
    (void)arg;
    if (ipaddr) {
        s_resolved_ip = *ipaddr;
    } else {
        ip_addr_set_zero(&s_resolved_ip);
    }
    s_dns_done = true;
}

static bool resolve_target(const char *host, ip_addr_t *out_ip) {
    /* 1. Проверяем, не является ли цель уже числовым IPv4 (например, "8.8.8.8") */
    if (ip4addr_aton(host, ip_2_ip4(out_ip))) {
        return true;
    }

    /* 2. Если DNS-сервер не назначен DHCP, выставляем резервный Google DNS (8.8.8.8) */
    const ip_addr_t *dns_srv = dns_getserver(0);
    if (ip_addr_isany(dns_srv)) {
        ip_addr_t fallback_dns;
        IP_ADDR4(&fallback_dns, 8, 8, 8, 8);
        dns_setserver(0, &fallback_dns);
    }

    all_displays_kprint("Resolving %s via DNS...\n\r", host);

    s_dns_done = false;
    ip_addr_set_zero(&s_resolved_ip);

    err_t err = dns_gethostbyname(host, &s_resolved_ip, uos_dns_found_callback, NULL);

    if (err == ERR_OK) {
        *out_ip = s_resolved_ip;
        return true;
    }

    if (err == ERR_INPROGRESS) {
        uint32_t start = sys_now();
        while (!s_dns_done && (sys_now() - start < DNS_TIMEOUT_MS)) {
            sched_yield();
        }

        if (s_dns_done && !ip_addr_isany(&s_resolved_ip)) {
            *out_ip = s_resolved_ip;
            return true;
        }
    }

    return false;
}

/* ========================================================================= */
/*                          ICMP ECHO RECEIVE CALLBACK                       */
/* ========================================================================= */

static u8_t ping_recv(void *arg, struct raw_pcb *pcb, struct pbuf *p, const ip_addr_t *addr) {
    (void)arg;
    (void)pcb;
    (void)addr;

    if (!p) return 0;

    /* Извлекаем заголовок IPv4 */
    struct ip_hdr *iphdr = (struct ip_hdr *)p->payload;
    u16_t ip_hlen = (u16_t)(IPH_HL(iphdr) * 4);

    if (p->tot_len >= ip_hlen + sizeof(struct icmp_echo_hdr)) {
        /* Смещаемся к заголовку ICMP */
        pbuf_remove_header(p, ip_hlen);
        struct icmp_echo_hdr *iecho = (struct icmp_echo_hdr *)p->payload;

        /* Проверяем: это ICMP Echo Reply на наш пакет? */
        if (iecho->type == ICMP_ER && iecho->id == lwip_htons(PING_ID)) {
            if (iecho->seqno == lwip_htons(s_session.seq_num)) {
                s_session.rtt_ms = sys_now() - s_session.time_sent;
                s_session.ttl = IPH_TTL(iphdr);
                s_session.got_reply = true;
                pbuf_free(p);
                return 1; /* Пакет обработан нами */
            }
        }
    }

    pbuf_free(p);
    return 0;
}

/* ========================================================================= */
/*                               КОМАНДА PING                                */
/* ========================================================================= */

void cmd_ping(const char *raw_target, uint32_t count) {
    if (!raw_target || raw_target[0] == '\0') {
        all_displays_kprint("Usage: ping <host|ip>\n\r");
        return;
    }

    /* 1. Санитизация адреса: отсекаем случайно указанный порт (например, "ya.ru:80") */
    char target[128];
    size_t i = 0;
    while (raw_target[i] && raw_target[i] != ':' && i < sizeof(target) - 1) {
        target[i] = raw_target[i];
        i++;
    }
    target[i] = '\0';

    /* 2. Разрешение адреса (DNS или IPv4) */
    ip_addr_t dest_ip;
    if (!resolve_target(target, &dest_ip)) {
        all_displays_kprint("ping: cannot resolve %s: Unknown host\n\r", target);
        return;
    }

    char ip_str[16];
    ip4addr_ntoa_r(ip_2_ip4(&dest_ip), ip_str, sizeof(ip_str));

    all_displays_kprint("PING %s (%s) %d(%d) bytes of data.\n\r",
                       target, ip_str, PING_DATA_SIZE, (int)(PING_DATA_SIZE + sizeof(struct icmp_echo_hdr) + 20));

    /* 3. Создаем RAW сокет ICMP */
    struct raw_pcb *pcb = raw_new(IP_PROTO_ICMP);
    if (!pcb) {
        all_displays_kprint("ping: failed to allocate raw socket\n\r");
        return;
    }

    raw_recv(pcb, ping_recv, NULL);
    raw_bind(pcb, IP_ADDR_ANY);

    uint32_t transmitted = 0;
    uint32_t received = 0;
    uint32_t min_rtt = 0xFFFFFFFF;
    uint32_t max_rtt = 0;
    uint64_t sum_rtt = 0;

    /* 4. Цикл отправки Echo Request */
    for (uint32_t seq = 1; seq <= count; seq++) {
        size_t packet_size = sizeof(struct icmp_echo_hdr) + PING_DATA_SIZE;
        struct pbuf *p = pbuf_alloc(PBUF_IP, (u16_t)packet_size, PBUF_RAM);
        if (!p) {
            all_displays_kprint("ping: out of memory\n\r");
            break;
        }

        struct icmp_echo_hdr *iecho = (struct icmp_echo_hdr *)p->payload;
        iecho->type   = ICMP_ECHO;
        iecho->code   = 0;
        iecho->chksum = 0;
        iecho->id     = lwip_htons(PING_ID);
        iecho->seqno  = lwip_htons((u16_t)seq);

        /* Заполняем тело пакета тестовыми байтами */
        uint8_t *data = (uint8_t *)(iecho + 1);
        for (int j = 0; j < PING_DATA_SIZE; j++) {
            data[j] = (uint8_t)('a' + (j % 26));
        }

        /* Вычисляем контрольную сумму */
        iecho->chksum = inet_chksum(p->payload, p->len);

        /* Засекаем время и отправляем */
        s_session.seq_num   = (uint16_t)seq;
        s_session.got_reply = false;
        s_session.time_sent = sys_now();

        raw_sendto(pcb, p, &dest_ip);
        pbuf_free(p);
        transmitted++;

        /* Ждем ответа до 1000 мс */
        uint32_t wait_start = sys_now();
        while (!s_session.got_reply && (sys_now() - wait_start < PING_TIMEOUT_MS)) {
            sched_yield();
        }

        if (s_session.got_reply) {
            received++;
            uint32_t rtt = s_session.rtt_ms;
            if (rtt < min_rtt) min_rtt = rtt;
            if (rtt > max_rtt) max_rtt = rtt;
            sum_rtt += rtt;

            all_displays_kprint("%d bytes from %s: icmp_seq=%d ttl=%d time=%d ms\n\r",
                               PING_DATA_SIZE + (int)sizeof(struct icmp_echo_hdr),
                               ip_str, seq, s_session.ttl, rtt);
        } else {
            all_displays_kprint("Request timeout for icmp_seq %d\n\r", seq);
        }

        /* Пауза между пингами (1 секунда) */
        if (seq < count) {
            delay_ms(1000);
        }
    }

    raw_remove(pcb);

    /* 5. Итоговая статистика */
    uint32_t loss = transmitted ? ((transmitted - received) * 100) / transmitted : 0;
    all_displays_kprint("\n\r--- %s ping statistics ---\n\r", target);
    all_displays_kprint("%d packets transmitted, %d received, %d%% packet loss\n\r",
                       transmitted, received, loss);

    if (received > 0) {
        uint32_t avg_rtt = (uint32_t)(sum_rtt / received);
        all_displays_kprint("rtt min/avg/max = %d/%d/%d ms\n\r", min_rtt, avg_rtt, max_rtt);
    }
}