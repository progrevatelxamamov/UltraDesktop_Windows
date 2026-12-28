#ifndef NETSERVICE_H
#define NETSERVICE_H

#include <stddef.h>

void net_thread(void *arg);

int net_tap_names(char names[][16], int max);
int net_tap_read(const char *name, void *buf, size_t len);
int net_tap_write(const char *name, const void *buf, size_t len);

#endif
