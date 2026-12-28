#ifndef NET_PING_H
#define NET_PING_H

#include <stdint.h>
#include <stdbool.h>

/* Запуск команды ping.
 * target: IP-адрес (1.1.1.1), домен (google.com) или адрес с портом (ya.ru:443)
 * count:  количество пакетов (обычно 4)
 */
void cmd_ping(const char *target, uint32_t count);

#endif /* NET_PING_H */